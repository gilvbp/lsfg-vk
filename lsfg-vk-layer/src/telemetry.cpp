/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "telemetry.hpp"
#include "hud.hpp"
#include "lsfg-vk-nvlink/gpu.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <exception>
#include <iostream>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <unistd.h>
#include <vulkan/vulkan_core.h>

using namespace lsfgvk;
using namespace lsfgvk::layer;

namespace {
    constexpr auto WINDOW = std::chrono::seconds(2);
    constexpr uint64_t WATCH_SLICE_NS{50ULL * 1000 * 1000}; // how long stopping may take

    double ms(std::chrono::steady_clock::duration duration) {
        return std::chrono::duration<double, std::milli>(duration).count();
    }

    bool isOne(const char* variable) {
        const char* value = std::getenv(variable);
        return value && std::string_view(value) == "1";
    }

    /// @return seconds from an environment variable, 0 if unset or invalid
    double secondsFrom(const char* variable) {
        const char* text = std::getenv(variable);
        if (!text) return 0.0;
        const std::string_view view{text};
        unsigned value{};
        const auto [end, error] = std::from_chars(view.begin(), view.end(), value);
        if (error != std::errc{} || end != view.end()) {
            std::cerr << "lsfg-vk: stats: ignoring " + std::string(variable)
                + ", it has to be a whole number of seconds\n";
            return 0.0;
        }
        return static_cast<double>(value);
    }

    /// identifies this process in a file shared by many
    const std::string& runId() {
        static const std::string id = std::to_string(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count())
            + "-" + std::to_string(getpid());
        return id;
    }

    int64_t unixMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
}

std::string Telemetry::pciAddress(const vk::Vulkan& vk) {
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT
    };
    VkPhysicalDeviceProperties2 props{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &pci
    };
    vk.fi().GetPhysicalDeviceProperties2(vk.physdev(), &props);
    if (!pci.pciDomain && !pci.pciBus && !pci.pciDevice && !pci.pciFunction)
        return {}; // not reported by the driver
    std::array<char, 32> text{};
    std::snprintf(text.data(), text.size(), "%04x:%02x:%02x.%x", // NOLINT (vararg)
        pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
    return text.data();
}

bool Telemetry::logging() {
    static const bool logging = []() {
        const bool stats = isOne("LSFGVK_STATS");
        if (!stats && std::getenv("LSFGVK_STATS_CSV"))
            std::cerr << "lsfg-vk: stats: LSFGVK_STATS_CSV needs LSFGVK_STATS=1\n";
        if (!stats && hud::options().mode == hud::Mode::Off && isOne("LSFGVK_CUDA_TIMING"))
            std::cerr << "lsfg-vk: stats: LSFGVK_CUDA_TIMING needs LSFGVK_STATS=1 or LSFGVK_HUD=full\n";
        return stats;
    }();
    return logging;
}

bool Telemetry::timeCopies() {
    return (logging() || hud::options().mode == hud::Mode::Full) && isOne("LSFGVK_CUDA_TIMING");
}

std::unique_ptr<Telemetry> Telemetry::create(const vk::Vulkan& vk,
        const vk::Vulkan& generator, Subject subject) {
    if (!logging() && !subject.overlay) return nullptr;
    try {
        return std::unique_ptr<Telemetry>(new Telemetry(vk, generator, std::move(subject)));
    } catch (const std::exception& e) { // the game matters more
        std::cerr << "lsfg-vk: stats: unable to start: " + std::string(e.what()) + "\n";
        return nullptr;
    }
}

Telemetry::Telemetry(const vk::Vulkan& vk, const vk::Vulkan& generator, Subject subject) :
        vk(vk), subject(std::move(subject)) {
    static std::atomic<uint64_t> swapchains{};
    this->identity = {
        .run = runId(),
        .swapchain = ++swapchains,
        .width = this->subject.extent.width,
        .height = this->subject.extent.height,
        .format = this->subject.format == VK_FORMAT_R16G16B16A16_SFLOAT ? "rgba16f" : "rgba8",
        .multiplier = this->subject.multiplier,
        .transport = this->subject.transport,
        .gamePci = pciAddress(vk),
        .generatorPci = pciAddress(generator)
    };

    this->reporter = std::thread([this]() { this->report(); });
    if (this->subject.timeline) {
        try {
            this->watcher = std::thread([this]() { this->watch(); });
        } catch (const std::exception&) {
            this->subject.timeline = VK_NULL_HANDLE; // the other figures do not need it
        }
    }
}

Telemetry::~Telemetry() {
    this->stop = true;
    this->wake.release();
    if (this->watcher.joinable()) // first, it leaves results for the reporter
        this->watcher.join();
    {
        const std::scoped_lock lock(this->finishMutex);
        this->finish = true;
    }
    this->finishing.notify_one();
    this->reporter.join();
}

Telemetry::Scope::Scope(Telemetry* telemetry, Phase phase) :
        telemetry(telemetry), phase(phase) {
    if (!telemetry) return;
    this->start = Clock::now();
    if (phase == Phase::Call)
        telemetry->beginCall(this->start);
}

Telemetry::Scope::~Scope() {
    if (!this->telemetry) return;
    const auto now = Clock::now();
    auto& current = this->telemetry->current;
    switch (this->phase) {
        case Phase::Call: this->telemetry->endCall(this->start, now); break;
        case Phase::Previous: current.previousMs += ms(now - this->start); break;
        case Phase::Acquire: current.acquireMs += ms(now - this->start); break;
        case Phase::Present: current.presentMs += ms(now - this->start); break;
    }
}

void Telemetry::beginCall(Clock::time_point now) {
    this->current = {};
    if (!this->started) {
        this->started = true;
        this->firstFrame.store(now.time_since_epoch().count(), std::memory_order_release);
        return;
    }
    this->current.gameMs = ms(now - this->lastEnd);
}

void Telemetry::endCall(Clock::time_point start, Clock::time_point now) {
    this->current.layerMs = ms(now - start);
    this->lastEnd = now;
    if (this->current.presented) {
        // calls that failed in between are part of what the player had to wait
        if (this->lastRealStart != Clock::time_point{})
            this->current.intervalMs = ms(start - this->lastRealStart);
        this->lastRealStart = start;
    }
    if (!this->samples.push(this->current))
        this->lostSamples.fetch_add(1, std::memory_order_relaxed);
}

void Telemetry::generation(uint64_t captured, uint64_t generated) {
    if (!this->subject.timeline) return;
    if (this->pending.push({ captured, generated }))
        this->wake.release();
    else
        this->lostGenerations.fetch_add(1, std::memory_order_relaxed);
}

bool Telemetry::reached(uint64_t value) {
    const VkSemaphoreWaitInfo waitInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &this->subject.timeline,
        .pValues = &value
    };
    while (!this->stop) {
        const auto res = this->vk.df().WaitSemaphoresKHR(this->vk.dev(), &waitInfo, WATCH_SLICE_NS);
        if (res != VK_TIMEOUT)
            return res == VK_SUCCESS; // presenting reports a lost device already
    }
    return false;
}

void Telemetry::watch() noexcept {
    while (true) {
        this->wake.acquire();
        if (this->stop) return;
        const auto frame = this->pending.pop();
        if (!frame) continue;

        if (!this->reached(frame->captured)) return;
        const auto captured = Clock::now();
        if (!this->reached(frame->generated)) return;
        const auto elapsed = Clock::now() - captured;

        // every copy of this frame is done by now
        const auto times = this->subject.bridge ? this->subject.bridge->copyTimes() : std::nullopt;

        const std::scoped_lock lock(this->resultMutex);
        this->generationTimes.add(ms(elapsed));
        if (times) {
            if (!this->copies) this->copies.emplace();
            this->copies->merge(*times);
        }
    }
}

void Telemetry::report() noexcept {
    try {
        const double warmup = secondsFrom("LSFGVK_STATS_WARMUP");
        const double limit = secondsFrom("LSFGVK_STATS_DURATION");
        const bool log = logging();
        std::optional<stats::CsvFile> csv{};
        if (const char* path = std::getenv("LSFGVK_STATS_CSV"); log && path && *path)
            csv.emplace(path);

        // counters start before the first frame, so nothing of it is missed
        const auto traffic = [this]() {
            return this->subject.bridge ? std::optional(this->subject.bridge->traffic()) : std::nullopt;
        };
        auto lastTraffic = traffic();

        const std::string name = std::to_string(this->identity.swapchain);
        stats::Period total{};
        std::optional<Clock::time_point> begin{};
        Clock::time_point windowBegin{};
        double warmed{};
        uint64_t windows{};
        bool quiet{false};
        bool summarized{false};

        // the hud fails on its own, the log goes on
        auto* overlay = this->subject.overlay;
        std::deque<stats::Period> recent{};
        const auto draw = [&](const stats::Period& window) {
            if (!overlay) return;
            try {
                if (!window.calls) { // old figures say nothing about what comes next
                    recent.clear();
                    overlay->publish(nullptr);
                    return;
                }
                recent.push_back({ .intervals = window.intervals });
                if (recent.size() > hud::RECENT_WINDOWS) recent.pop_front();
                stats::Period merged{};
                for (const auto& period : recent) merged.merge(period);

                hud::Snapshot snapshot{
                    .window = window,
                    .recentLow = stats::figures(merged).low
                };
                if (overlay->mode() == hud::Mode::Full) {
                    snapshot.game = nvlink::gpuLoad(this->identity.gamePci);
                    if (this->identity.transport != "single")
                        snapshot.generator = nvlink::gpuLoad(this->identity.generatorPci);
                }
                overlay->publish(&snapshot);
            } catch (const std::exception& e) {
                std::cerr << "lsfg-vk: hud: stopped: " + std::string(e.what()) + "\n";
                overlay = nullptr;
            }
        };

        const auto summarize = [&]() {
            summarized = true;
            if (!total.calls || !log) return;
            std::cerr << stats::logLine("stats summary of swapchain " + name + " ("
                + this->identity.transport + ")", total) << std::flush;
            if (csv) csv->append(stats::csvRow("summary", this->identity, std::nullopt, unixMs(), total));
        };

        bool finished{false};
        while (!finished) {
            {
                std::unique_lock lock(this->finishMutex);
                finished = this->finishing.wait_for(lock, WINDOW, [this]() { return this->finish; });
            }

            if (!begin) {
                const auto first = this->firstFrame.load(std::memory_order_acquire);
                if (!first) continue; // nothing was presented yet
                begin = Clock::time_point(Clock::duration(first));
                windowBegin = *begin;
            }

            const auto now = Clock::now();
            stats::Period window{ .seconds = std::chrono::duration<double>(now - windowBegin).count() };
            windowBegin = now;
            while (const auto sample = this->samples.pop())
                window.add(*sample);
            window.lostSamples = this->lostSamples.exchange(0, std::memory_order_relaxed);
            window.lostGenerations = this->lostGenerations.exchange(0, std::memory_order_relaxed);
            {
                const std::scoped_lock lock(this->resultMutex);
                window.generation = std::exchange(this->generationTimes, {});
                window.copies = std::exchange(this->copies, std::nullopt);
            }
            if (const auto current = traffic(); current && lastTraffic) {
                window.sentBytes = current->sentBytes - lastTraffic->sentBytes;
                window.returnedBytes = current->returnedBytes - lastTraffic->returnedBytes;
                if (current->gameTxBytes && lastTraffic->gameTxBytes)
                    window.gameTxBytes = *current->gameTxBytes - *lastTraffic->gameTxBytes;
                if (current->generatorTxBytes && lastTraffic->generatorTxBytes)
                    window.generatorTxBytes = *current->generatorTxBytes - *lastTraffic->generatorTxBytes;
                lastTraffic = current;
            }

            const bool warming = warmed < warmup;
            if (warming) warmed += window.seconds;

            // say once that nothing is being presented instead of every two seconds
            if (window.calls || !quiet) draw(window);
            if (log && (window.calls || !quiet))
                std::cerr << stats::logLine(warming ? "stats (warmup)" : "stats", window) << std::flush;
            quiet = !window.calls;
            if (csv)
                csv->append(stats::csvRow(warming ? "warmup" : summarized ? "after" : "window",
                    this->identity, ++windows, unixMs(), window));

            if (!log || warming || summarized) continue;
            total.merge(window);
            if (limit > 0.0 && total.seconds >= limit) summarize();
        }
        if (!summarized) summarize();
    } catch (const std::exception& e) {
        std::cerr << "lsfg-vk: stats: stopped: " + std::string(e.what()) + "\n";
    }
}
