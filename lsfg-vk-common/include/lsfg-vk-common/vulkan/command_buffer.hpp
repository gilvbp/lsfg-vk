/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "../helpers/pointers.hpp"
#include "buffer.hpp"
#include "descriptor_set.hpp"
#include "image.hpp"
#include "shader.hpp"
#include "vulkan.hpp"

#include <cstdint>
#include <utility>
#include <vector>

#include <vulkan/vulkan_core.h>

namespace vk {

    using Barrier = VkImageMemoryBarrier;

    /// vulkan command buffer
    class CommandBuffer {
    public:
        /// create a command buffer
        /// @param vk the vulkan instance
        /// @throws ls::vulkan_error on failure
        CommandBuffer(const vk::Vulkan& vk);

        /// begin recording commands
        /// @param vk the vulkan instance
        /// @throws ls::vulkan_error on failure
        void begin(const vk::Vulkan& vk) const;

        /// blit an image
        /// @param vk the vulkan instance
        /// @param preBarriers image memory barriers to apply before blit
        /// @param images source and destination images
        /// @param extent the extent of the blit
        /// @param postBarriers image memory barriers to apply after blit
        /// throws ls::vulkan_error on failure
        void blitImage(const vk::Vulkan& vk,
            const std::vector<vk::Barrier>& preBarriers,
            std::pair<VkImage, VkImage> images, VkExtent2D extent,
            const std::vector<vk::Barrier>& postBarriers) const;

        /// insert a bunch of barriers
        /// @param vk the vulkan instance
        /// @param barriers image memory barriers to apply
        /// throws ls::vulkan_error on failure
        void insertBarriers(const vk::Vulkan& vk,
            const std::vector<vk::Barrier>& barriers) const;

        /// dispatch a compute shader
        /// @param vk the vulkan instance
        /// @param shader the compute shader
        /// @param set the descriptor set
        /// @param barriers image memory barriers to apply
        /// @param x dispatch size in X
        /// @param y dispatch size in Y
        /// @param z dispatch size in Z
        void dispatch(const vk::Vulkan& vk, const vk::Shader& shader, const vk::DescriptorSet& set,
            const std::vector<vk::Barrier>& barriers,
            uint32_t x, uint32_t y, uint32_t z) const;

        /// copy buffer to image
        /// @param vk the vulkan instance
        /// @param buffer the source buffer
        /// @param image the destination image
        void copyBufferToImage(const vk::Vulkan& vk,
            const vk::Buffer& buffer, const vk::Image& image) const;

        /// copy image to buffer, for reading results back
        /// @param vk the vulkan instance
        /// @param preBarrier barrier moving the image to TRANSFER_SRC_OPTIMAL
        /// @param image the source image
        /// @param buffer the destination buffer
        /// @param postBarrier barrier to apply after the copy
        void copyImageToBuffer(const vk::Vulkan& vk,
            const vk::Barrier& preBarrier,
            const vk::Image& image, const vk::Buffer& buffer,
            const vk::Barrier& postBarrier) const;

        /// replace an image with the contents of a buffer and leave it in
        /// TRANSFER_SRC_OPTIMAL. waits for earlier transfers, later ones wait for it
        /// @param vk the vulkan instance
        /// @param buffer the source buffer, already written by the host
        /// @param image the destination image
        void replaceImage(const vk::Vulkan& vk,
            const vk::Buffer& buffer, const vk::Image& image) const;

        /// cover a part of an image that is ready to be presented, and leave it ready
        /// to be presented. everything recorded or submitted earlier is waited for.
        /// the bits of a pixel are copied as they are, whatever the format
        /// @param vk the vulkan instance
        /// @param cover an image in TRANSFER_SRC_OPTIMAL with texels of the same size
        /// @param image an image in PRESENT_SRC_KHR
        /// @param offset where to put the cover, which has to fit
        void coverPresentable(const vk::Vulkan& vk,
            const vk::Image& cover, VkImage image, VkOffset2D offset) const;

        /// end recording commands
        /// @param vk the vulkan instance
        /// @throws ls::vulkan_error on failure
        void end(const vk::Vulkan& vk) const;

        /// submit the command buffer
        /// @param vk the vulkan instance
        /// @param waitSemaphores the semaphores to wait on
        /// @param waitTimelineSemaphore the timeline semaphore to wait on
        /// @param waitValue the value to wait for
        /// @param signalSemaphores the semaphores to signal
        /// @param signalTimelineSemaphore the timeline semaphore to signal
        /// @param signalValue the value to signal
        /// @param fence optional fence to signal on completion
        /// @throws ls::vulkan_error on failure
        void submit(const vk::Vulkan& vk,
            std::vector<VkSemaphore> waitSemaphores,
            VkSemaphore waitTimelineSemaphore, uint64_t waitValue,
            std::vector<VkSemaphore> signalSemaphores,
            VkSemaphore signalTimelineSemaphore, uint64_t signalValue,
            VkFence fence = VK_NULL_HANDLE) const;

        /// submit the command buffer instantly
        /// @param vk the vulkan instance
        /// @throws ls::vulkan_error on failure
        void submit(const vk::Vulkan& vk) const;
    private:
        ls::owned_ptr<VkCommandBuffer> commandBuffer;
    };
}
