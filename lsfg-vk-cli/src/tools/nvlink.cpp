/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "nvlink.hpp"
#include "lsfg-vk-backend/lsfgvk.hpp"
#include "lsfg-vk-common/helpers/errors.hpp"
#include "lsfg-vk-common/helpers/gpu_selector.hpp"
#include "lsfg-vk-common/helpers/paths.hpp"
#include "lsfg-vk-common/vulkan/buffer.hpp"
#include "lsfg-vk-common/vulkan/command_buffer.hpp"
#include "lsfg-vk-common/vulkan/exchange.hpp"
#include "lsfg-vk-common/vulkan/fence.hpp"
#include "lsfg-vk-common/vulkan/image.hpp"
#include "lsfg-vk-common/vulkan/timeline_semaphore.hpp"
#include "lsfg-vk-common/vulkan/vulkan.hpp"
#include "lsfg-vk-nvlink/bridge.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>
#include <vulkan/vulkan_core.h>

using namespace lsfgvk;
using namespace lsfgvk::cli;

namespace {
    using Clock = std::chrono::steady_clock;

    constexpr uint64_t TIMEOUT{5ULL * 1000 * 1000 * 1000};

    /// identify a physical device the same way the backend does
    bool matches(const vk::VulkanInstanceFuncs& fi, VkPhysicalDevice device,
            const std::string& selector) {
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT
        };
        VkPhysicalDeviceProperties2 props{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &pci
        };
        fi.GetPhysicalDeviceProperties2(device, &props);

        std::array<char, 14> ids{};
        std::snprintf(ids.data(), ids.size(), "0x%04X:0x%04X", // NOLINT (vararg)
            props.properties.vendorID & 0xFFFF, props.properties.deviceID & 0xFFFF);
        return ls::matchesGpu(selector,
            std::string(std::to_array(props.properties.deviceName).data()), ids.data(),
            std::to_string(pci.pciBus) + ":" + std::to_string(pci.pciDevice) + "."
                + std::to_string(pci.pciFunction));
    }

    /// deterministic frame: gradients and a moving box
    std::vector<uint8_t> makeFrame(VkExtent2D extent, bool hdr, size_t n) {
        const size_t pixel = hdr ? 8 : 4;
        std::vector<uint8_t> data(pixel * extent.width * extent.height);
        const size_t box = extent.height / 4;
        const size_t left = (n * 16) % (extent.width - box);
        for (size_t y = 0; y < extent.height; ++y) {
            for (size_t x = 0; x < extent.width; ++x) {
                const bool inside = x >= left && x < left + box && y >= box && y < 2 * box;
                const std::array<uint8_t, 4> color{
                    static_cast<uint8_t>(inside ? 240 : x * 255 / extent.width),
                    static_cast<uint8_t>(inside ? (x - left) * 255 / box : y * 255 / extent.height),
                    static_cast<uint8_t>(((x / 32) ^ (y / 32)) & 1 ? 160 : 40),
                    255
                };
                uint8_t* out = &data[(y * extent.width + x) * pixel];
                for (size_t c = 0; c < 4; ++c) {
                    if (!hdr) {
                        out[c] = color.at(c);
                        continue;
                    }
                    // positive half floats up to 2.0, monotonic in the input
                    const auto half = static_cast<uint16_t>(0x3000 + color.at(c) * 16);
                    out[2 * c] = static_cast<uint8_t>(half & 0xFF);
                    out[2 * c + 1] = static_cast<uint8_t>(half >> 8);
                }
            }
        }
        return data;
    }

    vk::Barrier barrier(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
            VkAccessFlags src, VkAccessFlags dst, uint32_t srcFamily, uint32_t dstFamily) {
        return {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = src,
            .dstAccessMask = dst,
            .oldLayout = oldLayout,
            .newLayout = newLayout,
            .srcQueueFamilyIndex = srcFamily,
            .dstQueueFamilyIndex = dstFamily,
            .image = image,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .levelCount = 1,
                .layerCount = 1
            }
        };
    }

    /// frame generation as seen by a game running on `vk`
    class Session {
    public:
        Session(const vk::Vulkan& vk, backend::Instance& lsfg, const cli::nvlink::Options& opts) :
                vk(vk), lsfg(lsfg), capture(vk),
                extent{ static_cast<uint32_t>(opts.width), static_cast<uint32_t>(opts.height) },
                format(opts.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM),
                generated(static_cast<size_t>(opts.multiplier) - 1) {
            lsfgvk::nvlink::GameExports exports{};
            for (size_t i = 0; i < 2 + this->generated; ++i) {
                int fd{-1};
                const auto& image = this->images.emplace_back(vk, this->extent, this->format,
                    VK_IMAGE_USAGE_SAMPLED_BIT |
                        (i < 2 ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
                    std::nullopt, &fd);
                exports.imageFds.push_back(fd);
                exports.imageSizes.push_back(image.getAllocationSize());
            }
            for (size_t i = 0; i < this->generated; ++i)
                this->arrivals.emplace_back(vk::CommandBuffer(vk), vk::Fence(vk));
            this->sync.emplace(vk, 0, std::nullopt, &exports.syncFd);

            std::vector<int> fds = exports.imageFds;
            fds.push_back(exports.syncFd);
            if (vk.deviceUUID() != lsfg.selectedDeviceUUID()) {
                const char* timing = std::getenv("LSFGVK_CUDA_TIMING");
                const bool timeCopies = timing && std::string(timing) == "1";
                this->bridge = std::make_unique<lsfgvk::nvlink::Bridge>(
                    vk, lsfg.vulkan(), this->extent, this->format, exports, timeCopies);
                const auto workerFds = this->bridge->exportWorkerFds();
                for (const int fd : fds) close(fd);
                fds = workerFds;
            }

            std::vector<vk::ExchangeDescriptor> descs{};
            for (size_t i = 0; i < this->images.size(); ++i)
                descs.push_back({ fds.at(i), 0, 0, backend::EXCHANGE_MODIFIER_OPAQUE,
                    this->format, this->extent });
            const std::span<const vk::ExchangeDescriptor> all{descs};
            this->ctx = &lsfg.openContext(all.first(2), all.subspan(2),
                lsfg.selectedDeviceUUID(), backend::EXCHANGE_MODIFIER_OPAQUE, fds.back(),
                this->extent.width, this->extent.height, opts.hdr,
                1.0F / opts.flow, opts.performance_mode);

            // same starting point as in the layer
            const vk::CommandBuffer cmdbuf{vk};
            std::vector<vk::Barrier> barriers{};
            for (const auto& image : this->images)
                barriers.push_back(barrier(image.handle(),
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, 0,
                    vk.queueFamily(), VK_QUEUE_FAMILY_EXTERNAL));
            cmdbuf.begin(vk);
            cmdbuf.insertBarriers(vk, barriers);
            cmdbuf.end(vk);
            cmdbuf.submit(vk);
        }
        ~Session() {
            this->bridge.reset(); // drains before the backend waits for its device
            this->lsfg.closeContext(*this->ctx);
        }
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
        Session(Session&&) = delete;
        Session& operator=(Session&&) = delete;

        /// replace the next source image, blocking
        void upload(const std::vector<uint8_t>& frame) {
            const auto& image = this->images.at(this->frame % 2);
            const vk::Buffer staging{this->vk, frame.data(), frame.size(),
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
            const vk::CommandBuffer cmdbuf{this->vk};
            cmdbuf.begin(this->vk);
            cmdbuf.insertBarriers(this->vk, { barrier(image.handle(),
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, 0,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED) });
            cmdbuf.copyBufferToImage(this->vk, staging, image);
            cmdbuf.insertBarriers(this->vk, { barrier(image.handle(),
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, 0, 0,
                this->vk.queueFamily(), VK_QUEUE_FAMILY_EXTERNAL) });
            cmdbuf.end(this->vk);
            cmdbuf.submit(this->vk);
        }

        /// generate frames from the current source images
        /// @return milliseconds until the first and the last generated frame
        std::pair<double, double> generate() {
            const auto begin = Clock::now();
            const auto elapsed = [&begin]() {
                return std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
            };

            this->lsfg.scheduleFrames(*this->ctx);
            // signaled by the queue like the capture in the layer, not by the host
            this->capture.begin(this->vk);
            this->capture.end(this->vk);
            this->capture.submit(this->vk, {}, VK_NULL_HANDLE, 0,
                {}, this->sync->handle(), this->value);
            if (this->bridge)
                this->bridge->transfer(this->frame % 2, this->value);

            // wait on the queue like the blits of the layer. a host wait on a
            // semaphore signaled by cuda may sleep about 10 ms past the signal
            for (size_t i = 0; i < this->generated; ++i) {
                auto& [cmdbuf, fence] = this->arrivals.at(i);
                fence.reset(this->vk);
                cmdbuf.begin(this->vk);
                cmdbuf.end(this->vk);
                cmdbuf.submit(this->vk, {}, this->sync->handle(), this->value + 1 + i,
                    {}, VK_NULL_HANDLE, 0, fence.handle());
            }

            double first{};
            for (size_t i = 0; i < this->generated; ++i) {
                if (!this->arrivals.at(i).second.wait(this->vk, TIMEOUT))
                    throw ls::error("timeout waiting for a generated frame");
                if (!i) first = elapsed();
            }
            this->value += 1 + this->generated;
            this->frame++;
            return { first, elapsed() };
        }

        /// read a generated frame back
        std::vector<uint8_t> download(size_t i) const {
            const auto& image = this->images.at(2 + i);
            std::vector<uint8_t> data(static_cast<size_t>(this->extent.width) * this->extent.height
                * (this->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4));
            const vk::Buffer staging{this->vk, data.data(), data.size(),
                VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            const vk::CommandBuffer cmdbuf{this->vk};
            cmdbuf.begin(this->vk);
            cmdbuf.copyImageToBuffer(this->vk,
                barrier(image.handle(),
                    VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    0, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_QUEUE_FAMILY_EXTERNAL, this->vk.queueFamily()),
                image, staging,
                barrier(image.handle(),
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_TRANSFER_READ_BIT, 0,
                    this->vk.queueFamily(), VK_QUEUE_FAMILY_EXTERNAL));
            cmdbuf.end(this->vk);
            cmdbuf.submit(this->vk);
            staging.read(this->vk, data.data());
            return data;
        }

        [[nodiscard]] size_t outputs() const { return this->generated; }
        [[nodiscard]] const auto& link() const { return this->bridge; }
    private:
        const vk::Vulkan& vk; // NOLINT (reference member)
        backend::Instance& lsfg; // NOLINT (reference member)
        vk::CommandBuffer capture;
        VkExtent2D extent;
        VkFormat format;
        size_t generated;

        std::deque<vk::Image> images; // two sources, then destinations
        std::vector<std::pair<vk::CommandBuffer, vk::Fence>> arrivals; // one per output
        std::optional<vk::TimelineSemaphore> sync;
        std::unique_ptr<lsfgvk::nvlink::Bridge> bridge;
        backend::Context* ctx{};
        uint64_t value{1};
        size_t frame{};
    };

    /// time frame generation for a while and print the result
    void measure(Session& session, const std::string& name, int seconds) {
        for (size_t i = 0; i < 50; ++i) // reach steady clocks
            session.generate();

        // the frames above are not part of the measurement
        std::optional<lsfgvk::nvlink::CopyTimes> copies{};
        if (session.link() && session.link()->copyTimes()) copies.emplace();

        std::vector<double> first{};
        std::vector<double> last{};
        const auto begin = Clock::now();
        const auto end = begin + std::chrono::seconds(seconds);
        while (Clock::now() < end) {
            const auto [a, b] = session.generate();
            if (copies)
                if (const auto times = session.link()->copyTimes()) copies->merge(*times);
            first.push_back(a);
            last.push_back(b);
        }
        const double total = std::chrono::duration<double>(Clock::now() - begin).count();

        const auto print = [](const char* label, std::vector<double>& values) {
            std::ranges::sort(values);
            double sum{};
            for (const double value : values) sum += value;
            const auto at = [&values](double q) {
                return values.at(static_cast<size_t>(q * static_cast<double>(values.size() - 1)));
            };
            std::cout << "    " << label << " mean " << sum / static_cast<double>(values.size())
                << "  p50 " << at(0.5) << "  p95 " << at(0.95) << "  p99 " << at(0.99)
                << "  max " << values.back() << " ms\n";
        };
        if (copies) {
            const auto mean = [](const lsfgvk::nvlink::CopyTime& time) {
                return time.count ? time.totalMs / static_cast<double>(time.count) : 0.0;
            };
            std::cout << std::fixed << std::setprecision(3) << "  copies of " << copies->frames
                << " frames (" << copies->lost << " lost): send " << mean(copies->send) << " + "
                << mean(copies->sendLanding) << ", return " << mean(copies->giveBack) << " + "
                << mean(copies->giveBackLanding) << " ms each\n";
        }
        std::cout << std::fixed << std::setprecision(3) << "  " << name << ": "
            << static_cast<double>(last.size()) / total << " real frames/s\n";
        print("first generated frame", first);
        print("last generated frame ", last);
    }
}

int cli::nvlink::run(const Options& opts) {
    try {
        if (opts.flow < 0.25F || opts.flow > 1.0F)
            throw ls::error("flow scale must be between 0.25 and 1.0");
        if (opts.multiplier < 2)
            throw ls::error("multiplier must be 2 or greater");
        if (opts.width < 64 || opts.height < 64)
            throw ls::error("width and height must be 64 or greater");
        if (opts.duration < 0 || opts.frames < 0)
            throw ls::error("duration and frames must not be negative");

        const vk::Vulkan vk{
            "lsfg-vk-nvlink", vk::version{2, 0, 0},
            "lsfg-vk-nvlink-engine", vk::version{2, 0, 0},
            [&opts](const vk::VulkanInstanceFuncs& fi,
                    const std::vector<VkPhysicalDevice>& devices) {
                for (const VkPhysicalDevice& device : devices)
                    if (matches(fi, device, opts.render_gpu))
                        return device;
                throw ls::error("failed to find specified GPU: " + opts.render_gpu);
            }
        };

        const std::string dll = opts.dll ? *opts.dll : ls::findShaderDll().string();
        const auto createBackend = [&opts, &dll](const std::string& selector) {
            return std::make_unique<backend::Instance>(
                [&selector](const std::string& name,
                        std::pair<const std::string&, const std::string&> ids,
                        const std::optional<std::string>& pci) {
                    return ls::matchesGpu(selector, name, ids.first + ":" + ids.second, pci);
                },
                dll, opts.allow_fp16);
        };
        const auto local = createBackend(opts.render_gpu);
        const auto remote = createBackend(opts.gpu);

        const auto probe = lsfgvk::nvlink::probe(vk, remote->vulkan());
        std::cout << "nvlink: " << probe.detail << '\n';
        if (!probe.usable)
            return EXIT_FAILURE;

        const VkExtent2D extent{
            static_cast<uint32_t>(opts.width), static_cast<uint32_t>(opts.height)
        };
        // the reference finishes before the bridge is used, so that neither of
        // the two measurements competes with the other one
        std::vector<std::vector<uint8_t>> expected{};
        {
            Session reference{vk, *local, opts};
            for (int n = 0; n < opts.frames; ++n) {
                reference.upload(makeFrame(extent, opts.hdr, static_cast<size_t>(n)));
                reference.generate();
                for (size_t i = 0; i < reference.outputs(); ++i)
                    expected.push_back(reference.download(i));
            }
            if (opts.duration)
                measure(reference, "one gpu", opts.duration);
        }

        size_t different{};
        size_t distinct{};
        bool confirmed{};
        {
            Session bridged{vk, *remote, opts};
            size_t k{};
            for (int n = 0; n < opts.frames; ++n) {
                bridged.upload(makeFrame(extent, opts.hdr, static_cast<size_t>(n)));
                bridged.generate();
                for (size_t i = 0; i < bridged.outputs(); ++i, ++k) {
                    if (bridged.download(i) != expected.at(k)) different++;
                    if (k && expected.at(k) != expected.at(k - 1)) distinct++;
                }
            }
            if (opts.duration)
                measure(bridged, "two gpus over nvlink", opts.duration);

            const auto usage = bridged.link()->usage();
            confirmed = usage.confirmed || !usage.known;
            std::cout << "  route: " << (usage.known ? usage.text : "unknown, no counters") << '\n';
        }

        if (opts.frames)
            std::cout << "  compared " << expected.size() << " generated frames: " << different
                << " differ, " << distinct << " change from one to the next\n";
        // identical outputs would also match if generation did nothing at all
        const bool ok = !different && confirmed && (opts.frames < 2 || distinct);
        std::cout << (ok ? "PASS" : "FAIL") << '\n';
        return ok ? EXIT_SUCCESS : EXIT_FAILURE;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
}
