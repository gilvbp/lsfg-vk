/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "telemetry.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <vulkan/vulkan_core.h>

using namespace lsfgvk::layer;

namespace {
    constexpr auto PERIOD = std::chrono::seconds(2);
    constexpr uint64_t WATCH_SLICE_NS{50ULL * 1000 * 1000}; // how long stopping may take

    double ms(std::chrono::steady_clock::duration duration) {
        return std::chrono::duration<double, std::milli>(duration).count();
    }
}

void Telemetry::Series::add(Clock::duration value) {
    this->sum += value;
    this->worst = std::max(this->worst, value);
    ++this->count;
}

std::unique_ptr<Telemetry> Telemetry::create(const vk::Vulkan& vk,
        VkSemaphore timeline) {
    const char* enabled = std::getenv("LSFGVK_STATS");
    if (!enabled || std::string_view(enabled) != "1")
        return nullptr;
    return std::unique_ptr<Telemetry>(new Telemetry(vk, timeline));
}

Telemetry::Telemetry(const vk::Vulkan& vk, VkSemaphore timeline) :
        vk(vk), timeline(timeline) {
    if (this->timeline)
        this->watcher = std::thread([this]() { this->watch(); });
}

Telemetry::~Telemetry() {
    {
        const std::scoped_lock lock(this->mutex);
        this->stop = true;
    }
    this->wake.notify_one();
    if (this->watcher.joinable())
        this->watcher.join();
}

Telemetry::Scope::Scope(Telemetry* telemetry) : Scope(telemetry, Phase::Count) {
    if (this->telemetry)
        this->telemetry->beginCall(this->start);
}

Telemetry::Scope::Scope(Telemetry* telemetry, Phase phase) :
        telemetry(telemetry), phase(phase),
        start(telemetry ? Clock::now() : Clock::time_point{}) {}

Telemetry::Scope::~Scope() {
    if (!this->telemetry) return;
    const auto now = Clock::now();
    if (this->phase == Phase::Count)
        this->telemetry->endCall(this->start, now);
    else
        this->telemetry->phases.at(static_cast<size_t>(this->phase)).add(now - this->start);
}

void Telemetry::beginCall(Clock::time_point now) {
    if (this->lastStart == Clock::time_point{}) {
        this->periodStart = now;
    } else {
        this->interval.add(now - this->lastStart);
        this->game.add(now - this->lastEnd);
    }
    this->lastStart = now;

    // at the start of a call everything collected belongs to complete frames
    if (now - this->periodStart >= PERIOD)
        this->report(now);
}

void Telemetry::endCall(Clock::time_point start, Clock::time_point now) {
    this->layer.add(now - start);
    this->lastEnd = now;
}

void Telemetry::generation(uint64_t captured, uint64_t generated) {
    if (!this->timeline) return;
    {
        const std::scoped_lock lock(this->mutex);
        this->pending.push({ captured, generated });
    }
    this->wake.notify_one();
}

bool Telemetry::reached(uint64_t value) {
    const VkSemaphoreWaitInfo waitInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &this->timeline,
        .pValues = &value
    };
    while (true) {
        const auto res = this->vk.df().WaitSemaphoresKHR(this->vk.dev(), &waitInfo, WATCH_SLICE_NS);
        if (res != VK_TIMEOUT)
            return res == VK_SUCCESS; // presenting reports a lost device already

        const std::scoped_lock lock(this->mutex);
        if (this->stop) return false;
    }
}

void Telemetry::watch() noexcept {
    std::unique_lock lock(this->mutex);
    while (true) {
        this->wake.wait(lock, [this]() { return this->stop || !this->pending.empty(); });
        if (this->stop) return;
        const auto frame = this->pending.front();
        this->pending.pop();
        lock.unlock();

        if (!this->reached(frame.captured)) return;
        const auto captured = Clock::now();
        if (!this->reached(frame.generated)) return;
        const auto elapsed = Clock::now() - captured;

        lock.lock();
        this->generationTime.add(elapsed);
    }
}

void Telemetry::report(Clock::time_point now) {
    Series generated{};
    {
        const std::scoped_lock lock(this->mutex);
        generated = std::exchange(this->generationTime, {});
    }

    const double seconds = std::chrono::duration<double>(now - this->periodStart).count();
    const auto perFrame = [](const Series& series, size_t frames) {
        return frames ? ms(series.sum) / static_cast<double>(frames) : 0.0;
    };
    const auto phase = [this](Phase phase) -> const Series& {
        return this->phases.at(static_cast<size_t>(phase));
    };
    const size_t frames = this->layer.count;
    const double layerTime = perFrame(this->layer, frames);
    const double previous = perFrame(phase(Phase::Previous), frames);
    const double acquire = perFrame(phase(Phase::Acquire), frames);
    const double present = perFrame(phase(Phase::Present), frames);

    // built as a whole, the game may be writing to the same stream
    std::ostringstream out;
    out << std::fixed << std::setprecision(1)
        << "lsfg-vk: stats: " << static_cast<double>(frames) / seconds << " real + "
        << static_cast<double>(this->generatedFrames) / seconds << " generated fps"
        << std::setprecision(2)
        << " | frame " << perFrame(this->interval, this->interval.count)
        << " ms (worst " << ms(this->interval.worst) << ")"
        << " | game " << perFrame(this->game, this->game.count)
        << " ms | layer " << layerTime << " ms: previous " << previous
        << ", acquire " << acquire << ", present " << present
        << ", other " << std::max(0.0, layerTime - previous - acquire - present);
    if (generated.count)
        out << " | generation " << perFrame(generated, generated.count)
            << " ms (worst " << ms(generated.worst) << ")";
    out << '\n';
    std::cerr << out.str() << std::flush;

    this->periodStart = now;
    this->interval = {};
    this->game = {};
    this->layer = {};
    this->phases = {};
    this->generatedFrames = 0;
}
