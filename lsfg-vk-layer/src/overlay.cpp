/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "overlay.hpp"
#include "hud.hpp"
#include "lsfg-vk-common/vulkan/buffer.hpp"
#include "lsfg-vk-common/vulkan/command_buffer.hpp"
#include "lsfg-vk-common/vulkan/image.hpp"
#include "lsfg-vk-common/vulkan/vulkan.hpp"

#include <atomic>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <vulkan/vulkan_core.h>

using namespace lsfgvk;
using namespace lsfgvk::layer;

namespace {
    /// @return whether blue comes first, nullopt for formats without support
    std::optional<bool> blueFirst(VkFormat format) {
        switch (format) {
            case VK_FORMAT_R8G8B8A8_UNORM:
            case VK_FORMAT_R8G8B8A8_SRGB:
            case VK_FORMAT_A8B8G8R8_UNORM_PACK32: // same bytes on little endian
            case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
                return false;
            case VK_FORMAT_B8G8R8A8_UNORM:
            case VK_FORMAT_B8G8R8A8_SRGB:
                return true;
            default:
                return std::nullopt;
        }
    }

    size_t sizeOf(const hud::Placement& placement) {
        return size_t{4} * placement.width * placement.height;
    }
}

std::unique_ptr<Overlay> Overlay::create(const vk::Vulkan& vk, hud::Setup setup,
        VkFormat format, VkColorSpaceKHR colorSpace) {
    const auto& options = hud::options();
    if (options.mode == hud::Mode::Off) return nullptr;

    const auto refuse = [](const std::string& reason) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            std::cerr << "lsfg-vk: hud: not shown, " + reason + "\n";
        return nullptr;
    };

    try {
        const auto bgra = blueFirst(format);
        if (!bgra || colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            return refuse("only sdr with 8 bits per channel is supported (format "
                + std::to_string(format) + ", color space " + std::to_string(colorSpace) + ")");

        const auto placement = hud::place(options,
            hud::compose(options.mode, setup, nullptr), setup.width, setup.height);
        if (!placement)
            return refuse("the image is too small");

        auto overlay = std::unique_ptr<Overlay>(
            new Overlay(vk, std::move(setup), *placement, *bgra));
        overlay->publish(nullptr);
        return overlay;
    } catch (const std::exception& e) { // the game matters more
        return refuse(e.what());
    }
}

Overlay::Overlay(const vk::Vulkan& vk, hud::Setup setup, hud::Placement placement, bool bgra) :
        vk(vk), options(hud::options()), setup(std::move(setup)), placement(placement),
        painter(bgra), pixels(sizeOf(placement)),
        // never sampled, but its view needs a usage that views support
        panel(vk, { placement.width, placement.height }, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                | VK_IMAGE_USAGE_SAMPLED_BIT) {
    for (size_t i = 0; i < 3; ++i)
        this->uploads.emplace_back(vk, this->pixels.data(), this->pixels.size(),
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
}

void Overlay::publish(const hud::Snapshot* snapshot) {
    this->painter.paint(hud::compose(this->options.mode, this->setup, snapshot),
        this->placement, this->pixels);
    this->uploads.at(this->mailbox.writing()).write(this->vk, this->pixels.data());
    this->mailbox.post();
}

void Overlay::update(const vk::CommandBuffer& commandBuffer) {
    if (this->mailbox.take())
        commandBuffer.replaceImage(this->vk, this->uploads.at(this->mailbox.reading()), this->panel);
}

void Overlay::draw(const vk::CommandBuffer& commandBuffer, VkImage image) const {
    commandBuffer.coverPresentable(this->vk, this->panel, image,
        { this->placement.x, this->placement.y });
}
