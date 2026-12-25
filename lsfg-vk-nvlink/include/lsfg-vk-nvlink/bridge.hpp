/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "lsfg-vk-common/vulkan/vulkan.hpp"
#include "lsfg-vk-nvlink/timing.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <vulkan/vulkan_core.h>

namespace lsfgvk::nvlink {

    /// result of probing a pair of gpus
    struct Probe {
        /// whether frames can cross between both gpus over nvlink
        bool usable{};
        /// whether nvlink data counters confirmed the route in both directions
        bool verified{};
        /// human readable reason or evidence
        std::string detail;
    };

    /// check whether a pair of gpus can exchange frames over nvlink.
    /// copies a small image in both directions and reads the nvlink counters.
    /// results are cached per pair for the lifetime of the process
    /// @param game device that renders and presents
    /// @param worker device that generates frames
    /// @return probe result, never throws for unsupported setups
    Probe probe(const vk::Vulkan& game, const vk::Vulkan& worker);

    /// nvlink usage of a bridge
    struct Usage {
        /// whether counters were available and frames were exchanged
        bool known{};
        /// whether the counters account for all frames in both directions
        bool confirmed{};
        /// human readable summary
        std::string text;
    };

    /// images and timeline exported by the game device as OPAQUE_FD
    struct GameExports {
        /// two source images followed by every destination image
        std::vector<int> imageFds;
        /// allocation size of each image
        std::vector<VkDeviceSize> imageSizes;
        /// timeline semaphore
        int syncFd{-1};
    };

    ///
    /// Carries frames between two gpus while each one believes it is alone.
    ///
    /// Both gpus own a full set of exchange images and one timeline semaphore.
    /// The timelines use identical values, exactly the ones documented for
    /// same-device contexts: `n` for a captured frame, `n + 1 + i` for the
    /// generated frame `i`. The bridge mirrors `n` from the game to the worker
    /// and the others back, moving the image that belongs to each value first.
    ///
    class Bridge {
    public:
        /// create a bridge
        /// @param game device that renders and presents, must outlive the bridge
        /// @param worker device that generates frames, must outlive the bridge
        /// @param extent extent of the images
        /// @param format format of the images (RGBA8 or RGBA16F)
        /// @param exports images and timeline of the game device. the file
        ///                descriptors are duplicated and stay owned by the caller
        /// @param timeCopies measure every copy with cuda events, see copyTimes()
        /// @throws ls::error on failure
        Bridge(const vk::Vulkan& game, const vk::Vulkan& worker,
            VkExtent2D extent, VkFormat format, const GameExports& exports,
            bool timeCopies = false);

        /// export the worker's images followed by its timeline semaphore, in
        /// the same order as GameExports
        /// @return file descriptors owned by the caller
        /// @throws ls::error on failure
        [[nodiscard]] std::vector<int> exportWorkerFds() const;

        /// enqueue the exchange of one frame, does not block.
        /// call after submitting the capture that signals `value` on the game
        /// timeline and after scheduling frame generation on the worker
        /// @param source index of the source image (0 or 1)
        /// @param value timeline value signaled by the capture
        /// @throws ls::error on failure
        void transfer(size_t source, uint64_t value);

        /// nvlink usage since creation
        [[nodiscard]] Usage usage() const;

        /// collect the copies that finished since the last call, does not wait.
        /// may be called next to transfer(), but by one thread at a time
        /// @return copy times, or nullopt if they are not being measured
        std::optional<CopyTimes> copyTimes();

        /// data moved since creation. may be called next to transfer()
        [[nodiscard]] Traffic traffic() const;

        Bridge(const Bridge&) = delete;
        Bridge& operator=(const Bridge&) = delete;
        Bridge(Bridge&&) = delete;
        Bridge& operator=(Bridge&&) = delete;
        /// logs the nvlink usage, waits for enqueued copies and releases anyone still waiting on them
        ~Bridge();
    private:
        class Impl;
        std::unique_ptr<Impl> impl;
    };

}
