/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "lsfg-vk-nvlink/bridge.hpp"
#include "lsfg-vk-common/helpers/errors.hpp"
#include "lsfg-vk-common/vulkan/vulkan.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <vulkan/vulkan_core.h>

using namespace lsfgvk;
using namespace lsfgvk::nvlink;

#ifndef LSFGVK_HAS_CUDA

class Bridge::Impl {};

Probe nvlink::probe(const vk::Vulkan&, const vk::Vulkan&) {
    return { .detail = "this build has no NVLink support (cuda.h was not found)" };
}
Bridge::Bridge(const vk::Vulkan&, const vk::Vulkan&, VkExtent2D, VkFormat, const GameExports&, bool) {
    throw ls::error("this build has no NVLink support (cuda.h was not found)");
}
Bridge::~Bridge() = default;
std::vector<int> Bridge::exportWorkerFds() const { return {}; }
void Bridge::transfer(size_t, uint64_t) {}
Usage Bridge::usage() const { return {}; }
std::optional<CopyTimes> Bridge::copyTimes() { return std::nullopt; }
Traffic Bridge::traffic() const { return {}; }

#else

#include "counters.hpp"
#include "cuda.hpp"
#include "lsfg-vk-common/vulkan/command_buffer.hpp"
#include "lsfg-vk-common/vulkan/image.hpp"
#include "lsfg-vk-common/vulkan/timeline_semaphore.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include <unistd.h>

namespace {
    using Uuid = std::array<uint8_t, 16>;

    /// file descriptor owned until a driver takes it over
    class Fd {
    public:
        explicit Fd(int fd) : fd(fd) {}
        ~Fd() { if (this->fd >= 0) close(this->fd); }
        Fd(const Fd&) = delete;
        Fd& operator=(const Fd&) = delete;
        Fd(Fd&& other) noexcept : fd(other.release()) {}
        Fd& operator=(Fd&&) = delete;

        [[nodiscard]] int get() const { return this->fd; }
        int release() { return std::exchange(this->fd, -1); }
        [[nodiscard]] Fd clone() const { return duplicate(this->fd); }

        static Fd duplicate(int fd) {
            const int copy = dup(fd);
            if (copy < 0)
                throw ls::error("dup() failed for an exported handle");
            return Fd{copy};
        }
    private:
        int fd;
    };

    /// cuda view of a gpu. primary contexts are kept until the process ends:
    /// games recreate swapchains often and creating a context is slow
    struct Board {
        CUdevice device{};
        CUcontext ctx{};
        std::string pci;
    };

    std::mutex boardMutex; // NOLINT (global variable)

    /// find the cuda device behind a vulkan device. both apis enumerate gpus
    /// in their own order and identical cards share a name, only the uuid is safe
    const Board& findBoard(const vk::Vulkan& vk) {
        static std::map<Uuid, Board> boards;
        const std::scoped_lock lock(boardMutex);

        const Uuid uuid = vk.deviceUUID();
        if (const auto it = boards.find(uuid); it != boards.end())
            return it->second;

        const auto& cu = cuda();
        int count{};
        cu.check(cu.cuDeviceGetCount(&count), "cuDeviceGetCount()");
        for (int i = 0; i < count; ++i) {
            Board board{};
            CUuuid id{};
            cu.check(cu.cuDeviceGet(&board.device, i), "cuDeviceGet()");
            cu.check(cu.cuDeviceGetUuid(&id, board.device), "cuDeviceGetUuid()");
            if (!std::equal(uuid.begin(), uuid.end(),
                    reinterpret_cast<const uint8_t*>(id.bytes)))
                continue;

            std::array<char, 32> pci{};
            cu.check(cu.cuDeviceGetPCIBusId(pci.data(), pci.size(), board.device),
                "cuDeviceGetPCIBusId()");
            board.pci = pci.data();
            cu.check(cu.cuDevicePrimaryCtxRetain(&board.ctx, board.device),
                "cuDevicePrimaryCtxRetain()");
            return boards.emplace(uuid, std::move(board)).first->second;
        }
        throw ls::error("a gpu is not visible to CUDA");
    }

    /// allow copies started by one gpu to reach the memory of the other
    void enablePeer(const Board& from, const Board& to) {
        const auto& cu = cuda();
        int access{};
        cu.check(cu.cuDeviceCanAccessPeer(&access, from.device, to.device),
            "cuDeviceCanAccessPeer()");
        if (!access)
            throw ls::error("CUDA peer access from " + from.pci + " to " + to.pci
                + " is not available");

        const Current current(from.ctx);
        const auto res = cu.cuCtxEnablePeerAccess(to.ctx, 0);
        if (res != CUDA_ERROR_PEER_ACCESS_ALREADY_ENABLED)
            cu.check(res, "cuCtxEnablePeerAccess()");
    }

    /// size of the images being exchanged
    struct Shape {
        VkExtent2D extent{};
        VkFormat format{};

        [[nodiscard]] size_t pitch() const {
            return static_cast<size_t>(this->extent.width)
                * (this->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4);
        }
        [[nodiscard]] size_t bytes() const { return this->pitch() * this->extent.height; }
    };

    /// optimal-tiled vulkan image seen by cuda on the same gpu
    struct SharedImage {
        Handle<CUexternalMemory> memory;
        Handle<CUmipmappedArray> levels;
        CUarray array{};

        SharedImage(const Board& board, const Shape& shape, Fd fd, VkDeviceSize size) {
            const auto& cu = cuda();
            const Current current(board.ctx);

            CUDA_EXTERNAL_MEMORY_HANDLE_DESC desc{};
            desc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
            desc.handle.fd = fd.get();
            desc.size = size;
            desc.flags = CUDA_EXTERNAL_MEMORY_DEDICATED; // vk::Image always is
            cu.check(cu.cuImportExternalMemory(
                this->memory.put(board.ctx, cu.cuDestroyExternalMemory), &desc),
                "cuImportExternalMemory()");
            fd.release(); // owned by cuda on success only

            CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC map{};
            map.arrayDesc.Width = shape.extent.width;
            map.arrayDesc.Height = shape.extent.height;
            map.arrayDesc.Format = shape.format == VK_FORMAT_R16G16B16A16_SFLOAT
                ? CU_AD_FORMAT_HALF : CU_AD_FORMAT_UNSIGNED_INT8;
            map.arrayDesc.NumChannels = 4;
            map.arrayDesc.Flags = CUDA_ARRAY3D_SURFACE_LDST;
            map.numLevels = 1;
            cu.check(cu.cuExternalMemoryGetMappedMipmappedArray(
                this->levels.put(board.ctx, cu.cuMipmappedArrayDestroy), this->memory, &map),
                "cuExternalMemoryGetMappedMipmappedArray()");
            cu.check(cu.cuMipmappedArrayGetLevel(&this->array, this->levels, 0),
                "cuMipmappedArrayGetLevel()");
        }
    };

    /// native cuda memory where a frame lands after crossing the bridge.
    /// NOT an optimization to remove: a peer copy between two allocations
    /// exported by vulkan succeeds but silently travels over pcie. nvlink is
    /// only used when one of the ends is native cuda memory
    struct Staging {
        Handle<CUdeviceptr> memory;

        Staging(const Board& board, const Shape& shape) {
            const auto& cu = cuda();
            const Current current(board.ctx);
            cu.check(cu.cuMemAlloc(this->memory.put(board.ctx, cu.cuMemFree), shape.bytes()),
                "cuMemAlloc()");
        }
    };

    struct Stream {
        Handle<CUstream> handle;

        explicit Stream(const Board& board) {
            const auto& cu = cuda();
            const Current current(board.ctx);
            cu.check(cu.cuStreamCreate(
                this->handle.put(board.ctx, cu.cuStreamDestroy), CU_STREAM_NON_BLOCKING),
                "cuStreamCreate()");
        }
    };

    struct Event {
        Handle<CUevent> handle;

        explicit Event(const Board& board, unsigned flags = CU_EVENT_DISABLE_TIMING) {
            const auto& cu = cuda();
            const Current current(board.ctx);
            cu.check(cu.cuEventCreate(
                this->handle.put(board.ctx, cu.cuEventDestroy), flags),
                "cuEventCreate()");
        }
    };

    /// time between two points of one stream. both events belong to the same gpu,
    /// clocks of different gpus are never compared
    struct Span {
        Event begin;
        Event end;

        explicit Span(const Board& board) :
            begin(board, CU_EVENT_DEFAULT), end(board, CU_EVENT_DEFAULT) {}
    };

    /// measures the copies of one frame at a time in a few reusable slots.
    /// statistics must never harm the frames, so nothing in here throws or waits
    class CopyTimer {
    public:
        /// events of one real frame
        struct Slot {
            Span send;
            Span sendLanding;
            std::deque<Span> giveBack;
            std::deque<Span> giveBackLanding;
            std::atomic<bool> pending{false}; // recorded, but not collected yet
            bool broken{false};

            Slot(const Board& game, const Board& worker, size_t generated) :
                    send(game), sendLanding(worker) {
                for (size_t i = 0; i < generated; ++i) {
                    this->giveBack.emplace_back(worker);
                    this->giveBackLanding.emplace_back(game);
                }
            }
            /// record an event behind everything the stream was given so far
            void mark(const Event& event, const Stream& stream) {
                if (cuda().cuEventRecord(event.handle, stream.handle) != CUDA_SUCCESS)
                    this->broken = true;
            }
        };

        CopyTimer(const Board& game, const Board& worker, size_t generated) :
                game(game) {
            if (!cuda().cuEventQuery || !cuda().cuEventElapsedTime)
                throw ls::error("the driver lacks the required functions");
            for (size_t i = 0; i < SLOTS; ++i)
                this->slots.emplace_back(game, worker, generated);
        }

        /// @return slot for the next frame, nullptr if all of them are in use
        Slot* next() {
            Slot& slot = this->slots.at(this->recorded % SLOTS);
            if (slot.pending.load(std::memory_order_acquire)) {
                this->lost.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
            slot.broken = false;
            return &slot;
        }
        /// hand a slot over to collect() once all of its events were recorded
        void commit(Slot& slot) {
            ++this->recorded;
            slot.pending.store(true, std::memory_order_release);
        }

        CopyTimes collect() {
            const auto& cu = cuda();
            CopyTimes times{ .lost = this->lost.exchange(0, std::memory_order_relaxed) };
            if (cu.cuCtxPushCurrent(this->game.ctx) != CUDA_SUCCESS)
                return times;

            while (true) {
                Slot& slot = this->slots.at(this->collected % SLOTS);
                if (!slot.pending.load(std::memory_order_acquire)) break;

                CopyTimes frame{ .frames = 1 };
                CUresult res = slot.broken ? CUDA_ERROR_INVALID_HANDLE : CUDA_SUCCESS;
                const auto read = [&cu, &res](const Span& span, CopyTime& time) {
                    if (res == CUDA_SUCCESS)
                        res = cu.cuEventQuery(span.end.handle);
                    float ms{};
                    if (res == CUDA_SUCCESS)
                        res = cu.cuEventElapsedTime(&ms, span.begin.handle, span.end.handle);
                    if (res == CUDA_SUCCESS)
                        time.add(static_cast<double>(ms));
                };
                read(slot.send, frame.send);
                read(slot.sendLanding, frame.sendLanding);
                for (const auto& span : slot.giveBack) read(span, frame.giveBack);
                for (const auto& span : slot.giveBackLanding) read(span, frame.giveBackLanding);
                if (res == CUDA_ERROR_NOT_READY) break;

                if (res == CUDA_SUCCESS)
                    times.merge(frame);
                else
                    ++times.lost;
                ++this->collected;
                slot.pending.store(false, std::memory_order_release);
            }

            CUcontext old{};
            cu.cuCtxPopCurrent(&old);
            return times;
        }
    private:
        static constexpr size_t SLOTS{8};

        const Board& game; // NOLINT (reference member)
        std::deque<Slot> slots;
        std::atomic<uint64_t> lost{};
        uint64_t recorded{};  // touched by transfer() only
        uint64_t collected{}; // touched by collect() only
    };

    /// timeline semaphore shared between vulkan and cuda on one gpu
    struct Timeline {
        vk::TimelineSemaphore semaphore; // for releasing waiters after a failure
        Handle<CUexternalSemaphore> handle;

        Timeline(const vk::Vulkan& vk, const Board& board, const Fd& fd) :
                semaphore(vk, 0, fd.clone().release()) {
            const auto& cu = cuda();
            const Current current(board.ctx);
            Fd copy = fd.clone();
            CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC desc{};
            desc.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_FD;
            desc.handle.fd = copy.get();
            cu.check(cu.cuImportExternalSemaphore(
                this->handle.put(board.ctx, cu.cuDestroyExternalSemaphore), &desc),
                "cuImportExternalSemaphore()");
            copy.release();
        }
        void wait(CUstream stream, uint64_t value) const {
            const auto& cu = cuda();
            const CUexternalSemaphore sem = this->handle;
            CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS params{};
            params.params.fence.value = value;
            cu.check(cu.cuWaitExternalSemaphoresAsync(&sem, &params, 1, stream),
                "cuWaitExternalSemaphoresAsync()");
        }
        void signal(CUstream stream, uint64_t value) const {
            const auto& cu = cuda();
            const CUexternalSemaphore sem = this->handle;
            CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS params{};
            params.params.fence.value = value;
            cu.check(cu.cuSignalExternalSemaphoresAsync(&sem, &params, 1, stream),
                "cuSignalExternalSemaphoresAsync()");
        }
    };

    /// image on `from` to staging memory on `to`
    void sendPeer(CUstream stream, const Board& from, const SharedImage& src,
            const Board& to, const Staging& dst, const Shape& shape) {
        CUDA_MEMCPY3D_PEER copy{};
        copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        copy.srcArray = src.array;
        copy.srcContext = from.ctx;
        copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
        copy.dstDevice = dst.memory;
        copy.dstContext = to.ctx;
        copy.dstPitch = copy.WidthInBytes = shape.pitch();
        copy.dstHeight = copy.Height = shape.extent.height;
        copy.Depth = 1;
        cuda().check(cuda().cuMemcpy3DPeerAsync(&copy, stream), "cuMemcpy3DPeerAsync()");
    }

    /// staging memory to image on the same gpu
    void landLocal(CUstream stream, const Staging& src, const SharedImage& dst,
            const Shape& shape) {
        CUDA_MEMCPY2D copy{};
        copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        copy.srcDevice = src.memory;
        copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
        copy.dstArray = dst.array;
        copy.srcPitch = copy.WidthInBytes = shape.pitch();
        copy.Height = shape.extent.height;
        cuda().check(cuda().cuMemcpy2DAsync(&copy, stream), "cuMemcpy2DAsync()");
    }

    /// whether a counter grew by at least 95% of a payload (KiB)
    bool carried(double kib, double payload) { return kib >= payload * 0.95; }

    /// copy a test image from one gpu to the other and read the counters
    /// @return whether counters were available
    bool testRoute(const vk::Vulkan& vk, const Board& from, const Board& to) {
        const auto& cu = cuda();
        const Shape shape{ { 1024, 1024 }, VK_FORMAT_R8G8B8A8_UNORM };
        constexpr size_t copies{8};

        int fd{-1};
        const vk::Image image{vk, shape.extent, shape.format,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            std::nullopt, &fd};
        const SharedImage shared{from, shape, Fd{fd}, image.getAllocationSize()};
        const Staging staging{to, shape};
        const Stream stream{from};

        const auto tx0 = readCounters(from.pci);
        const auto rx0 = readCounters(to.pci);
        {
            const Current current(from.ctx);
            for (size_t i = 0; i < copies; ++i)
                sendPeer(stream.handle, from, shared, to, staging, shape);
            cu.check(cu.cuStreamSynchronize(stream.handle), "cuStreamSynchronize()");
        }
        const auto tx1 = readCounters(from.pci);
        const auto rx1 = readCounters(to.pci);
        if (!tx0 || !rx0 || !tx1 || !rx1)
            return false;

        const double payload = static_cast<double>(shape.bytes() * copies) / 1024.0;
        if (!carried(tx1->tx - tx0->tx, payload) || !carried(rx1->rx - rx0->rx, payload))
            throw ls::error("copies from " + from.pci + " to " + to.pci
                + " did not travel over NVLink");
        return true;
    }
}

Probe nvlink::probe(const vk::Vulkan& game, const vk::Vulkan& worker) {
    static std::mutex mutex;
    static std::map<std::pair<Uuid, Uuid>, Probe> cache;
    const std::scoped_lock lock(mutex);

    const auto key = std::make_pair(game.deviceUUID(), worker.deviceUUID());
    if (const auto it = cache.find(key); it != cache.end())
        return it->second;

    Probe result{};
    try {
        if (key.first == key.second)
            throw ls::error("both sides are the same gpu");

        const Board& a = findBoard(game);
        const Board& b = findBoard(worker);
        enablePeer(a, b);
        enablePeer(b, a);
        const bool there = testRoute(game, a, b);
        const bool back = testRoute(worker, b, a);

        result.usable = true;
        result.verified = there && back;
        result.detail = a.pci + " <-> " + b.pci + (result.verified
            ? ", confirmed by the NVLink counters"
            : ", route not verified because NVML counters are unavailable");
    } catch (const std::exception& e) {
        result.detail = e.what();
    }
    return cache.emplace(key, std::move(result)).first->second;
}

namespace {
    /// keeps the clocks of a gpu up while frames are being generated.
    /// generation takes a few milliseconds of every frame, which the driver sees as
    /// an idle gpu: it lowers the clocks until those milliseconds have become many.
    /// clearing some memory in between makes it look busy. clocks follow the share of
    /// time spent on it: smaller or rarer clears were measured to not be enough
    class KeepAwake {
    public:
        explicit KeepAwake(const Board& board) : board(board), stream(board) {
            const Current current(board.ctx);
            cuda().check(cuda().cuMemAlloc(&this->memory, SIZE), "cuMemAlloc()");
            this->thread = std::thread([this]() { this->run(); });
        }
        ~KeepAwake() {
            {
                const std::scoped_lock lock(this->mutex);
                this->stop = true;
            }
            this->wake.notify_one();
            this->thread.join();
            if (cuda().cuCtxPushCurrent(this->board.ctx) != CUDA_SUCCESS) return;
            cuda().cuMemFree(this->memory);
            CUcontext old{};
            cuda().cuCtxPopCurrent(&old);
        }
        KeepAwake(const KeepAwake&) = delete;
        KeepAwake& operator=(const KeepAwake&) = delete;
        KeepAwake(KeepAwake&&) = delete;
        KeepAwake& operator=(KeepAwake&&) = delete;

        /// a frame is on its way, stay awake for the next ones
        void touch() {
            {
                const std::scoped_lock lock(this->mutex);
                this->until = Clock::now() + LINGER;
            }
            this->wake.notify_one();
        }
    private:
        using Clock = std::chrono::steady_clock;

        static constexpr size_t SIZE{64ULL << 20};
        static constexpr auto PERIOD = std::chrono::microseconds(100);
        static constexpr auto LINGER = std::chrono::milliseconds(500); // paused or minimized games

        void run() noexcept {
            const auto& cu = cuda();
            if (cu.cuCtxPushCurrent(this->board.ctx) != CUDA_SUCCESS) return;

            std::unique_lock lock(this->mutex);
            while (!this->stop) {
                if (Clock::now() >= this->until) {
                    this->wake.wait(lock);
                    continue;
                }

                lock.unlock();
                // clocks are a matter of speed only, so give up quietly
                const bool failed =
                    cu.cuMemsetD8Async(this->memory, 0, SIZE, this->stream.handle) != CUDA_SUCCESS
                    || cu.cuStreamSynchronize(this->stream.handle) != CUDA_SUCCESS;
                std::this_thread::sleep_for(PERIOD);
                lock.lock();
                if (failed) break;
            }
        }

        const Board& board; // NOLINT (reference member)
        Stream stream;
        CUdeviceptr memory{};

        std::mutex mutex;
        std::condition_variable wake;
        Clock::time_point until;
        bool stop{false};
        std::thread thread;
    };
}

class Bridge::Impl {
public:
    Impl(const vk::Vulkan& gameVk, const vk::Vulkan& workerVk,
            VkExtent2D extent, VkFormat format, const GameExports& exports,
            bool timeCopies) :
            shape{ extent, format },
            game(gameVk, Fd::duplicate(exports.syncFd)),
            worker(workerVk, createTimeline(workerVk)) {
        if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R16G16B16A16_SFLOAT)
            throw ls::error("unsupported format for the NVLink bridge");
        if (exports.imageFds.size() < SOURCES + 1
                || exports.imageFds.size() != exports.imageSizes.size())
            throw ls::error("the NVLink bridge needs two sources and at least one destination");

        enablePeer(this->game.board, this->worker.board);
        enablePeer(this->worker.board, this->game.board);

        std::vector<vk::Barrier> barriers{};
        for (size_t i = 0; i < exports.imageFds.size(); ++i) {
            this->game.images.emplace_back(this->game.board, this->shape,
                Fd::duplicate(exports.imageFds.at(i)), exports.imageSizes.at(i));

            // same usage the backend declares when it imports the image
            int fd{-1};
            const auto& image = this->workerImages.emplace_back(workerVk, extent, format,
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                std::nullopt, &fd);
            this->workerFds.emplace_back(fd);
            this->worker.images.emplace_back(this->worker.board, this->shape,
                this->workerFds.back().clone(), image.getAllocationSize());

            barriers.push_back({
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL, // what cuda and the backend expect
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image.handle(),
                .subresourceRange = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .levelCount = 1,
                    .layerCount = 1
                }
            });

            // frames land on the opposite side of where they come from
            const bool source = i < SOURCES;
            if (source && i > 0) continue; // sources share one staging buffer
            const Board& landing = source ? this->worker.board : this->game.board;
            const Board& origin = source ? this->game.board : this->worker.board;
            this->staging.emplace_back(landing, this->shape);
            this->crossed.emplace_back(origin);
        }

        const vk::CommandBuffer cmdbuf{workerVk};
        cmdbuf.begin(workerVk);
        cmdbuf.insertBarriers(workerVk, barriers);
        cmdbuf.end(workerVk);
        cmdbuf.submit(workerVk); // wait for completion

        const char* sleepy = std::getenv("LSFGVK_NO_KEEP_AWAKE");
        if (!sleepy || std::string(sleepy) != "1")
            this->awake.emplace(this->worker.board);

        if (timeCopies) {
            try {
                this->timer = std::make_unique<CopyTimer>(this->game.board, this->worker.board,
                    this->generated());
            } catch (const std::exception& e) {
                std::cerr << "lsfg-vk: nvlink: copies are not being measured: " << e.what() << '\n';
            }
        }

        this->gameStart = readCounters(this->game.board.pci);
        this->workerStart = readCounters(this->worker.board.pci);
    }

    [[nodiscard]] std::vector<int> exportFds() const {
        std::vector<Fd> copies{};
        for (const auto& fd : this->workerFds)
            copies.push_back(fd.clone());
        copies.push_back(this->worker.syncFd.clone());

        std::vector<int> fds{};
        fds.reserve(copies.size());
        for (auto& copy : copies)
            fds.push_back(copy.release());
        return fds;
    }

    void transfer(size_t source, uint64_t value) {
        const auto& cu = cuda();
        const size_t generated = this->generated();

        // recorded first: a failure below leaves the drain enough to release
        // whoever waits for the values that will never be signaled
        this->captured = value;
        this->frames.fetch_add(1, std::memory_order_relaxed);
        if (this->awake) this->awake->touch();

        CopyTimer::Slot* slot = this->timer ? this->timer->next() : nullptr;
        // spans start behind the wait for whatever the copy depends on
        const auto copy = [slot](const Span* span, const Stream& stream, const auto& enqueue) {
            if (slot) slot->mark(span->begin, stream);
            enqueue();
            if (slot) slot->mark(span->end, stream);
        };

        {
            const Current current(this->game.board.ctx);
            this->game.timeline.wait(this->game.send.handle, value);
            copy(slot ? &slot->send : nullptr, this->game.send, [&]() {
                sendPeer(this->game.send.handle, this->game.board, this->game.images.at(source),
                    this->worker.board, this->staging.at(0), this->shape);
            });
            cu.check(cu.cuEventRecord(this->crossed.at(0).handle, this->game.send.handle),
                "cuEventRecord()");
        }
        {
            const Current current(this->worker.board.ctx);
            cu.check(cu.cuStreamWaitEvent(this->worker.land.handle,
                this->crossed.at(0).handle, 0), "cuStreamWaitEvent()");
            copy(slot ? &slot->sendLanding : nullptr, this->worker.land, [&]() {
                landLocal(this->worker.land.handle, this->staging.at(0),
                    this->worker.images.at(source), this->shape);
            });
            this->worker.timeline.signal(this->worker.land.handle, value);

            for (size_t i = 0; i < generated; ++i) {
                this->worker.timeline.wait(this->worker.send.handle, value + 1 + i);
                copy(slot ? &slot->giveBack.at(i) : nullptr, this->worker.send, [&]() {
                    sendPeer(this->worker.send.handle, this->worker.board,
                        this->worker.images.at(SOURCES + i),
                        this->game.board, this->staging.at(1 + i), this->shape);
                });
                cu.check(cu.cuEventRecord(this->crossed.at(1 + i).handle,
                    this->worker.send.handle), "cuEventRecord()");
            }
        }
        // each generated frame is delivered as soon as it arrives
        const Current current(this->game.board.ctx);
        for (size_t i = 0; i < generated; ++i) {
            cu.check(cu.cuStreamWaitEvent(this->game.land.handle,
                this->crossed.at(1 + i).handle, 0), "cuStreamWaitEvent()");
            copy(slot ? &slot->giveBackLanding.at(i) : nullptr, this->game.land, [&]() {
                landLocal(this->game.land.handle, this->staging.at(1 + i),
                    this->game.images.at(SOURCES + i), this->shape);
            });
            this->game.timeline.signal(this->game.land.handle, value + 1 + i);
        }
        if (slot) this->timer->commit(*slot);
    }

    std::optional<CopyTimes> copyTimes() {
        if (!this->timer) return std::nullopt;
        return this->timer->collect();
    }

    [[nodiscard]] Traffic traffic() const {
        const uint64_t sent = this->shape.bytes() * this->frames.load(std::memory_order_relaxed);
        Traffic traffic{ .sentBytes = sent, .returnedBytes = sent * this->generated() };
        if (const auto counters = readCounters(this->game.board.pci))
            traffic.gameTxBytes = counters->tx * 1024.0;
        if (const auto counters = readCounters(this->worker.board.pci))
            traffic.generatorTxBytes = counters->tx * 1024.0;
        return traffic;
    }

    [[nodiscard]] Usage usage() const {
        const auto gameNow = readCounters(this->game.board.pci);
        const auto workerNow = readCounters(this->worker.board.pci);
        const uint64_t frames = this->frames.load(std::memory_order_relaxed);
        if (!frames || !this->gameStart || !this->workerStart || !gameNow || !workerNow)
            return {};

        const double payload = static_cast<double>(this->shape.bytes())
            * static_cast<double>(frames) / 1024.0;
        const double sent = gameNow->tx - this->gameStart->tx;
        const double returned = workerNow->tx - this->workerStart->tx;
        const double expected = payload * static_cast<double>(this->generated());

        const bool confirmed = carried(sent, payload) && carried(returned, expected);

        std::array<char, 256> line{};
        std::snprintf(line.data(), line.size(), // NOLINT (vararg)
            "%llu frames, sent %.2f of %.2f GiB and returned %.2f of %.2f GiB over NVLink: %s",
            static_cast<unsigned long long>(frames),
            sent / 1048576.0, payload / 1048576.0,
            returned / 1048576.0, expected / 1048576.0,
            confirmed ? "confirmed" : "NOT CONFIRMED");
        return { .known = true, .confirmed = confirmed, .text = line.data() };
    }

    /// wait for all copies in the order they depend on each other
    void drain() noexcept {
        if (!this->captured) return;
        const uint64_t last = this->captured + this->generated();
        settle(this->game, this->game.send, this->captured);     // waits for the capture
        release(this->worker, this->captured);                   // after a failed enqueue
        settle(this->worker, this->worker.land, this->captured);
        settle(this->worker, this->worker.send, last);           // waits for the backend
        settle(this->game, this->game.land, last);
        release(this->game, last);
    }

    ~Impl() {
        this->drain();
        try {
            if (const auto usage = this->usage(); usage.known)
                std::cerr << "lsfg-vk: nvlink: " << usage.text << '\n';
        } catch (const std::exception&) {} // NOLINT (nothing left to do)
    }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
private:
    static constexpr size_t SOURCES{2};

    /// everything that lives on one gpu
    struct Side {
        const vk::Vulkan& vk; // NOLINT (reference member)
        const Board& board; // NOLINT (reference member)
        Fd syncFd;
        Timeline timeline;
        Stream send;
        Stream land;
        std::deque<SharedImage> images; // two sources, then destinations

        Side(const vk::Vulkan& vk, Fd fd) :
            vk(vk), board(findBoard(vk)), syncFd(std::move(fd)),
            timeline(vk, this->board, this->syncFd),
            send(this->board), land(this->board) {}
    };

    static Fd createTimeline(const vk::Vulkan& vk) {
        int fd{-1};
        const vk::TimelineSemaphore semaphore{vk, 0, std::nullopt, &fd};
        return Fd{fd}; // the payload lives as long as any handle to it
    }

    [[nodiscard]] size_t generated() const { return this->worker.images.size() - SOURCES; }

    /// signal a value nobody else will signal anymore
    static void release(const Side& side, uint64_t value) noexcept {
        try {
            if (!side.timeline.semaphore.wait(side.vk, value, 0))
                side.timeline.semaphore.signal(side.vk, value);
        } catch (const std::exception& e) {
            std::cerr << "lsfg-vk: nvlink: unable to release waiters: " << e.what() << '\n';
        }
    }

    /// wait for a stream. one that waits for work that was never submitted
    /// would block forever, so after a while its semaphore is released
    static void settle(const Side& side, const Stream& stream, uint64_t value) noexcept {
        const auto& cu = cuda();
        if (cu.cuCtxPushCurrent(side.board.ctx) != CUDA_SUCCESS) return;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (cu.cuStreamQuery(stream.handle) == CUDA_ERROR_NOT_READY) {
            if (std::chrono::steady_clock::now() > deadline) {
                release(side, value);
                cu.cuStreamSynchronize(stream.handle);
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }

        CUcontext old{};
        cu.cuCtxPopCurrent(&old);
    }

    Shape shape;
    Side game;
    Side worker;
    std::deque<vk::Image> workerImages;
    std::deque<Fd> workerFds;
    std::deque<Staging> staging; // the source, then every destination
    std::deque<Event> crossed; // peer copy into the matching staging buffer finished
    std::optional<KeepAwake> awake;
    std::unique_ptr<CopyTimer> timer; // only when copies are being measured

    uint64_t captured{};
    std::atomic<uint64_t> frames{};
    std::optional<Counters> gameStart;
    std::optional<Counters> workerStart;
};

Bridge::Bridge(const vk::Vulkan& game, const vk::Vulkan& worker,
        VkExtent2D extent, VkFormat format, const GameExports& exports, bool timeCopies) :
    impl(std::make_unique<Impl>(game, worker, extent, format, exports, timeCopies)) {}

Bridge::~Bridge() = default;

std::vector<int> Bridge::exportWorkerFds() const { return this->impl->exportFds(); }

void Bridge::transfer(size_t source, uint64_t value) { this->impl->transfer(source, value); }

Usage Bridge::usage() const { return this->impl->usage(); }

std::optional<CopyTimes> Bridge::copyTimes() { return this->impl->copyTimes(); }

Traffic Bridge::traffic() const { return this->impl->traffic(); }

#endif
