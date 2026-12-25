/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "lsfg-vk-nvlink/gpu.hpp"
#include "stats.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// contents and pixels of the hud, free of threads and vulkan
namespace lsfgvk::layer::hud {

    enum class Mode : uint8_t { Off, Compact, Full };
    enum class Corner : uint8_t { TopLeft, TopRight, BottomLeft, BottomRight };

    /// what the player asked for
    struct Options {
        Mode mode{Mode::Off};
        Corner corner{Corner::TopLeft};
        double scale{1.0};
        std::vector<std::string> complaints; ///< about values that were not understood
    };
    /// @param mode LSFGVK_HUD, nullptr if unset
    /// @param corner LSFGVK_HUD_POSITION, nullptr if unset
    /// @param scale LSFGVK_HUD_SCALE, nullptr if unset
    Options parse(const char* mode, const char* corner, const char* scale);
    /// options of this process, complains once
    const Options& options();

    /// what does not change during the life of a swapchain
    struct Setup {
        uint32_t width{};
        uint32_t height{};
        std::string format;
        size_t multiplier{};
        double flowScale{};
        std::string transport; ///< single, nvlink or dmabuf
        bool confirmed{};      ///< whether counters confirmed the route of nvlink
        bool copiesTimed{};
        std::string gamePci;
        std::string generatorPci;
    };

    /// figures of a finished window
    struct Snapshot {
        stats::Period window;
        std::optional<double> recentLow; ///< 1% low of the last RECENT_WINDOWS
        nvlink::GpuLoad game;
        nvlink::GpuLoad generator;
    };
    /// a window of two seconds is too short for a 1% low
    constexpr size_t RECENT_WINDOWS{5};

    struct Color { uint8_t r, g, b; };

    /// text on a grid of characters. size 1 is one cell high
    struct Text {
        double column{}; ///< of the left edge
        double row{};
        double size{1.0};
        Color color{};
        std::string text;
    };
    struct Page {
        size_t columns{};
        double rows{};
        std::vector<Text> texts;
    };

    /// arrange the figures. the size of the page only depends on mode and setup
    /// @param snapshot nullptr while the first window is being collected
    Page compose(Mode mode, const Setup& setup, const Snapshot* snapshot);

    /// position and size of the panel in pixels
    struct Placement {
        int32_t x{};
        int32_t y{};
        uint32_t width{};
        uint32_t height{};
        int cell{};    ///< height of a line
        int padding{}; ///< between border and text
    };
    /// @return nullopt if the image is too small for legible text
    std::optional<Placement> place(const Options& options, const Page& page,
        uint32_t width, uint32_t height);

    /// draws pages, keeps the glyphs of the sizes it was asked for
    class Painter {
    public:
        /// @param bgra whether blue comes first in memory
        explicit Painter(bool bgra) : bgra(bgra) {}
        /// @param pixels width * height * 4 bytes, replaced completely
        void paint(const Page& page, const Placement& placement, std::vector<uint8_t>& pixels);
    private:
        struct Glyphs {
            int width{};
            int height{};
            std::array<std::vector<uint8_t>, 95> coverage;
        };
        const Glyphs& glyphs(int height);

        bool bgra;
        std::vector<Glyphs> sizes;
    };

    /// hands the latest of three slots from one writer to one reader. neither waits,
    /// and what the reader did not pick up in time is replaced
    class Mailbox {
    public:
        /// slot that belongs to the writer
        [[nodiscard]] size_t writing() const { return this->back; }
        /// hand over the slot of the writer, who gets another one
        void post() {
            this->back = this->middle.exchange(this->back | FRESH, std::memory_order_acq_rel) & ~FRESH;
        }
        /// @return whether there was something new. the previous slot goes back to the writer
        bool take() {
            if (!(this->middle.load(std::memory_order_relaxed) & FRESH)) return false;
            this->front = this->middle.exchange(this->front, std::memory_order_acq_rel) & ~FRESH;
            return true;
        }
        /// slot that belongs to the reader
        [[nodiscard]] size_t reading() const { return this->front; }
    private:
        static constexpr size_t FRESH{4};
        size_t back{0};
        std::atomic<size_t> middle{1};
        size_t front{2};
    };

}
