/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "lsfg-vk-common/vulkan/vulkan.hpp"
#include "lsfg-vk-nvlink/bridge.hpp"
#include "overlay.hpp"
#include "stats.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>

#include <vulkan/vulkan_core.h>

namespace lsfgvk::layer {

    /// shows where the time of a frame goes. LSFGVK_STATS=1 prints a line every two
    /// seconds and a summary when the swapchain ends, an overlay gets the same figures.
    ///
    /// the presenting thread only takes timestamps and leaves them in a queue. sorting,
    /// printing and writing files happen on a thread of the telemetry, another one
    /// watches the timeline and collects the copy times
    class Telemetry {
    public:
        /// parts of a present call worth telling apart
        enum class Phase : uint8_t {
            Call,     ///< the whole call
            Previous, ///< waiting for the previous frame to finish
            Acquire,  ///< waiting for a swapchain image
            Present   ///< handing images to the driver
        };

        /// what is being observed
        struct Subject {
            /// signaled by captured and generated frames, VK_NULL_HANDLE if there is none
            VkSemaphore timeline{};
            /// nullptr unless frames cross over nvlink
            nvlink::Bridge* bridge{};
            /// nullptr unless the figures are to be drawn
            Overlay* overlay{};
            VkExtent2D extent{};
            VkFormat format{};
            size_t multiplier{};
            std::string transport;
        };

        /// whether statistics were asked for in the log
        static bool logging();
        /// pci address in the notation of lspci -D, empty if the driver does not report it
        static std::string pciAddress(const vk::Vulkan& vk);
        /// whether copies between gpus are to be measured
        static bool timeCopies();

        /// create the telemetry of a swapchain
        /// @param vk device of the game. it and the subject must outlive the telemetry
        /// @param generator device that generates frames, only used during creation
        /// @return nullptr if neither the log nor an overlay needs figures
        static std::unique_ptr<Telemetry> create(const vk::Vulkan& vk,
            const vk::Vulkan& generator, Subject subject);

        /// measures until the end of the scope, does nothing without telemetry
        class Scope {
        public:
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

        /// a generated frame was handed to the driver
        void generatedFrame() { ++this->current.generated; }
        /// the real frame was handed to the driver
        void realFrame() { this->current.presented = true; }

        Telemetry(const Telemetry&) = delete;
        Telemetry& operator=(const Telemetry&) = delete;
        Telemetry(Telemetry&&) = delete;
        Telemetry& operator=(Telemetry&&) = delete;
        ~Telemetry();
    private:
        using Clock = std::chrono::steady_clock;

        Telemetry(const vk::Vulkan& vk, const vk::Vulkan& generator, Subject subject);

        void beginCall(Clock::time_point now);
        void endCall(Clock::time_point start, Clock::time_point now);
        void watch() noexcept;
        /// @return false if the telemetry is being stopped or the device is gone
        bool reached(uint64_t value);
        void report() noexcept;

        // only touched by the thread that presents
        stats::Sample current;
        Clock::time_point lastRealStart;
        Clock::time_point lastEnd;
        bool started{false};

        const vk::Vulkan& vk; // NOLINT (reference member)
        Subject subject;
        stats::Identity identity;

        // presenting thread to reporter
        stats::Ring<stats::Sample, 4096> samples;
        std::atomic<uint64_t> lostSamples{};
        std::atomic<Clock::rep> firstFrame{};
        // presenting thread to watcher
        struct Pending {
            uint64_t captured;
            uint64_t generated;
        };
        stats::Ring<Pending, 64> pending;
        std::counting_semaphore<> wake{0};
        std::atomic<uint64_t> lostGenerations{};
        // watcher to reporter
        std::mutex resultMutex;
        stats::Series generationTimes;
        std::optional<nvlink::CopyTimes> copies;

        std::atomic<bool> stop{false}; // for the watcher
        std::mutex finishMutex;
        bool finish{false}; // for the reporter, once the watcher is done
        std::condition_variable finishing;
        std::thread watcher;
        std::thread reporter;
    };

}
