/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "hud.hpp"
#include "lsfg-vk-common/vulkan/buffer.hpp"
#include "lsfg-vk-common/vulkan/command_buffer.hpp"
#include "lsfg-vk-common/vulkan/image.hpp"
#include "lsfg-vk-common/vulkan/vulkan.hpp"

#include <cstdint>
#include <memory>
#include <vector>

#include <vulkan/vulkan_core.h>

namespace lsfgvk::layer {

    /// draws the hud onto images that are about to be presented.
    /// one thread publishes figures, the presenting one records commands
    class Overlay {
    public:
        /// @param vk device of the game, must outlive the overlay
        /// @param format format of the swapchain images
        /// @return nullptr if the hud is off or impossible, which is logged once
        static std::unique_ptr<Overlay> create(const vk::Vulkan& vk, hud::Setup setup,
            VkFormat format, VkColorSpaceKHR colorSpace);

        /// show new figures from the next frame on
        /// @param snapshot nullptr while there are none
        /// @throws ls::vulkan_error on failure
        void publish(const hud::Snapshot* snapshot);

        [[nodiscard]] hud::Mode mode() const { return this->options.mode; }

        /// fetch published figures. record once per frame, before any draw() of it and
        /// after the commands of the previous frame completed
        void update(const vk::CommandBuffer& commandBuffer);
        /// draw onto an image in PRESENT_SRC_KHR
        void draw(const vk::CommandBuffer& commandBuffer, VkImage image) const;

        Overlay(const Overlay&) = delete;
        Overlay& operator=(const Overlay&) = delete;
        Overlay(Overlay&&) = delete;
        Overlay& operator=(Overlay&&) = delete;
        ~Overlay() = default;
    private:
        Overlay(const vk::Vulkan& vk, hud::Setup setup, hud::Placement placement, bool bgra);

        const vk::Vulkan& vk; // NOLINT (reference member)
        const hud::Options& options; // NOLINT (reference member)
        hud::Setup setup;
        hud::Placement placement;

        // only touched by the thread that publishes
        hud::Painter painter;
        std::vector<uint8_t> pixels;

        hud::Mailbox mailbox;
        std::vector<vk::Buffer> uploads; // slots of the mailbox
        // an image, because copying a buffer onto one takes several times longer
        vk::Image panel;
    };

}
