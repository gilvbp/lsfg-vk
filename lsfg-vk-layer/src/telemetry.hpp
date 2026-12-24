/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "lsfg-vk-common/vulkan/vulkan.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>

#include <vulkan/vulkan_core.h>

namespace lsfgvk::layer {

    /// shows where the time of a frame goes. enabled by LSFGVK_STATS=1, prints a
    /// summary every two seconds while a swapchain is presenting
    class Telemetry {
    public:
        /// parts of a present call worth telling apart
        enum class Phase : uint8_t {
            Previous, /// waiting for the previous frame to finish
            Acquire,  /// waiting for a swapchain image
            Present,  /// handing images to the driver
            Count
        };

        /// create the telemetry of a swapchain
        /// @param vk device of the game, must outlive the telemetry
        /// @param timeline semaphore signaled by captured and generated frames, must
        ///                 outlive the telemetry. VK_NULL_HANDLE if there is none
        /// @return nullptr unless enabled by the environment
        static std::unique_ptr<Telemetry> create(const vk::Vulkan& vk,
            VkSemaphore timeline);

        /// measures until the end of the scope, does nothing without telemetry
        class Scope {
        public:
            /// measure a whole present call
            explicit Scope(Telemetry* telemetry);
            /// measure a part of it
            Scope(Telemetry* telemetry, Phase phase);
            ~Scope();

            Scope(const Scope&) = delete;
            Scope& operator=(const Scope&) = delete;
            Scope(Scope&&) = delete;
            Scope& operator=(Scope&&) = delete;
        private:
            Telemetry* telemetry;
            Phase phase;
            std::chrono::steady_clock::time_point start;
        };

        /// measure the generation of a frame. call before submitting the capture
        /// @param captured timeline value signaled by the capture
        /// @param generated timeline value signaled by the last generated frame
        void generation(uint64_t captured, uint64_t generated);

        /// count a generated frame that was presented
        void generatedFrame() { ++this->generatedFrames; }

        Telemetry(const Telemetry&) = delete;
        Telemetry& operator=(const Telemetry&) = delete;
        Telemetry(Telemetry&&) = delete;
        Telemetry& operator=(Telemetry&&) = delete;
        ~Telemetry();
    private:
        using Clock = std::chrono::steady_clock;

        /// average and worst case of a duration
        struct Series {
            Clock::duration sum{};
            Clock::duration worst{};
            size_t count{};

            void add(Clock::duration value);
        };

        Telemetry(const vk::Vulkan& vk, VkSemaphore timeline);

        void beginCall(Clock::time_point now);
        void endCall(Clock::time_point start, Clock::time_point now);
        void report(Clock::time_point now);
        void watch() noexcept;
        /// @return false if the telemetry is being stopped or the device is gone
        bool reached(uint64_t value);

        // only touched by the thread that presents
        Clock::time_point periodStart;
        Clock::time_point lastStart;
        Clock::time_point lastEnd;
        Series interval;
        Series game;
        Series layer;
        std::array<Series, static_cast<size_t>(Phase::Count)> phases;
        size_t generatedFrames{};

        // shared with the thread that watches the timeline
        const vk::Vulkan& vk; // NOLINT (reference member)
        VkSemaphore timeline;
        struct Pending {
            uint64_t captured;
            uint64_t generated;
        };
        std::mutex mutex;
        std::condition_variable wake;
        std::queue<Pending> pending;
        Series generationTime;
        bool stop{false};
        std::thread watcher;
    };

}
