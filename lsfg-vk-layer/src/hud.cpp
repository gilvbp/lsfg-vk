/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "hud.hpp"
#include "stats.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace lsfgvk;
using namespace lsfgvk::layer;
using namespace lsfgvk::layer::hud;

namespace {
#include "font.inc"

    constexpr double MIN_SCALE{0.5};
    constexpr double MAX_SCALE{3.0};
    constexpr double LINES_PER_IMAGE{56.0}; // at scale 1
    constexpr int MIN_CELL{12};             // smaller text is not legible

    constexpr Color BACKGROUND{ 16, 18, 22 };
    constexpr Color BRIGHT{ 240, 242, 245 };
    constexpr Color DIM{ 158, 166, 178 };
    constexpr Color REAL{ 110, 231, 135 };
    constexpr Color TITLE{ 122, 190, 255 };
    constexpr Color WARNING{ 255, 200, 87 };

    int cellWidth(int height) {
        return std::max(1, static_cast<int>(std::lround(
            static_cast<double>(height) * GLYPH_WIDTH / GLYPH_HEIGHT)));
    }

    /// number without the locale of the game
    std::string number(std::optional<double> value, int digits) {
        if (!value || !std::isfinite(*value)) return "N/A";
        std::array<char, 32> text{};
        const auto [end, error] = std::to_chars(text.data(), text.data() + text.size(),
            std::clamp(*value, 0.0, 99999.0), std::chars_format::fixed, digits);
        return { text.data(), end };
    }
    std::string number(std::optional<double> value, int digits, std::string_view unit) {
        auto text = number(value, digits);
        if (text != "N/A") text += unit;
        return text;
    }

    std::string route(const Setup& setup) {
        if (setup.transport == "nvlink") return setup.confirmed ? "NVLink" : "NVLink?";
        if (setup.transport == "dmabuf") return "DMA-BUF";
        return "Single GPU";
    }

    /// everyone knows domain 0
    std::string shortPci(const std::string& pci) {
        if (pci.empty()) return "N/A";
        return pci.starts_with("0000:") ? pci.substr(5) : pci;
    }

    /// adds lines to a page
    struct Writer {
        Page& page;

        void left(double column, Color color, std::string text, double size = 1.0) const {
            this->page.texts.push_back({ column, this->page.rows, size, color, std::move(text) });
        }
        /// @param end column behind the last character
        void right(double end, Color color, std::string text, double size = 1.0) const {
            const double width = static_cast<double>(text.size()) * size;
            this->left(std::max(0.0, end - width), color, std::move(text), size);
        }
        void next(double rows = 1.0) const { this->page.rows += rows; }
    };
}

Options hud::parse(const char* mode, const char* corner, const char* scale) {
    Options options{};
    const auto complain = [&options](const char* name, const char* value, const std::string& instead) {
        options.complaints.push_back(std::string(name) + "=" + value + " is not known, " + instead);
    };

    const std::string_view wanted{mode ? mode : ""};
    if (wanted == "1" || wanted == "compact")
        options.mode = Mode::Compact;
    else if (wanted == "full")
        options.mode = Mode::Full;
    else if (!wanted.empty() && wanted != "0")
        complain("LSFGVK_HUD", mode, "use 1 or full. the hud stays off");
    if (options.mode == Mode::Off) return options;

    const std::string_view position{corner ? corner : ""};
    if (position == "top-right")
        options.corner = Corner::TopRight;
    else if (position == "bottom-left")
        options.corner = Corner::BottomLeft;
    else if (position == "bottom-right")
        options.corner = Corner::BottomRight;
    else if (!position.empty() && position != "top-left")
        complain("LSFGVK_HUD_POSITION", corner, "using top-left");

    if (const std::string_view text{scale ? scale : ""}; !text.empty()) {
        double value{};
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end != text.data() + text.size()
                || !std::isfinite(value) || value <= 0.0)
            complain("LSFGVK_HUD_SCALE", scale, "using 1.0");
        else
            options.scale = std::clamp(value, MIN_SCALE, MAX_SCALE);
    }
    return options;
}

const Options& hud::options() {
    static const Options options = []() {
        auto parsed = parse(std::getenv("LSFGVK_HUD"), std::getenv("LSFGVK_HUD_POSITION"),
            std::getenv("LSFGVK_HUD_SCALE"));
        for (const auto& complaint : parsed.complaints)
            std::cerr << "lsfg-vk: hud: " + complaint + "\n";
        return parsed;
    }();
    return options;
}

Page hud::compose(Mode mode, const Setup& setup, const Snapshot* snapshot) {
    const bool full = mode == Mode::Full;
    Page page{ .columns = full ? size_t{50} : size_t{34} };
    const double end = static_cast<double>(page.columns);
    const Writer out{page};

    // values are left empty until there are any
    const stats::Period none{};
    const auto& window = snapshot ? snapshot->window : none;
    const auto figures = stats::figures(window);
    const auto show = [snapshot](std::string text) { return snapshot ? std::move(text) : std::string{}; };

    out.left(0, TITLE, "LSFG-VK");
    out.right(end, setup.transport == "nvlink" && !setup.confirmed ? WARNING : BRIGHT,
        route(setup) + "  " + std::to_string(setup.multiplier) + "x  Flow " + number(setup.flowScale, 2));
    out.next();
    if (full) {
        out.left(0, DIM, std::to_string(setup.width) + "x" + std::to_string(setup.height)
            + "  " + setup.format);
        if (setup.transport == "nvlink" && !setup.confirmed)
            out.right(end, WARNING, "route not confirmed");
        out.next();
    }
    out.next(0.4);

    // counted, not derived from the multiplier
    constexpr double BIG{1.5};
    const double first = std::floor(end * 0.3);
    const double second = std::floor(end * 0.63);
    out.right(first, DIM, "Real");
    out.right(second, DIM, "Gen");
    out.right(end, DIM, "Total FPS");
    out.next();
    if (snapshot) {
        out.right(first, REAL, number(figures.realFps, 1), BIG);
        out.right(second, BRIGHT, number(figures.generatedFps, 1), BIG);
        out.right(end, BRIGHT, number(figures.totalFps, 1), BIG);
    } else {
        out.right(end, BRIGHT, "Collecting...", BIG);
    }
    out.next(BIG + 0.4);

    if (!full) {
        const auto line = [&](std::string label, std::string value) {
            out.left(0, DIM, std::move(label));
            out.right(end, BRIGHT, show(std::move(value)));
            out.next();
        };
        line("1% low, last 10 s", number(snapshot ? snapshot->recentLow : std::nullopt, 1, " FPS"));
        line("P99", number(figures.p99, 1, " ms"));
        line("Generation", number(window.generation.average(), 1, " ms"));
        return page;
    }

    using Pair = std::pair<std::string, std::string>;
    const auto pairs = [&](Pair a, Pair b) {
        const double half = std::floor(end / 2.0) - 1.0;
        out.left(0, DIM, std::move(a.first));
        out.right(half, BRIGHT, show(std::move(a.second)));
        out.left(half + 2.0, DIM, std::move(b.first));
        out.right(end, BRIGHT, show(std::move(b.second)));
        out.next();
    };
    const auto ms = [](std::optional<double> value) { return number(value, 2, " ms"); };
    const auto worst = [&ms](const stats::Series& series) {
        return ms(series.count ? std::optional(series.worst) : std::nullopt);
    };
    const auto heading = [&](std::string text) {
        out.next(0.4);
        out.left(0, TITLE, std::move(text));
        out.next();
    };

    pairs({ "Frame", ms(window.interval.average()) }, { "P95", ms(figures.p95) });
    pairs({ "Worst", worst(window.interval) }, { "P99", ms(figures.p99) });
    pairs({ "Generation", ms(window.generation.average()) },
        { "1% low 10 s", number(snapshot ? snapshot->recentLow : std::nullopt, 1, " FPS") });
    pairs({ "  worst", worst(window.generation) }, {});

    heading("Present call, average");
    pairs({ "Game", ms(window.game.average()) }, { "Layer", ms(window.layer.average()) });
    pairs({ "  previous", ms(window.previous.average()) }, { "  acquire", ms(window.acquire.average()) });
    pairs({ "  present", ms(window.present.average()) }, { "  other", ms(stats::otherMs(window)) });

    if (setup.copiesTimed) {
        const nvlink::CopyTimes copies = window.copies.value_or(nvlink::CopyTimes{});
        const auto total = [&](const nvlink::CopyTime& time) {
            return ms(stats::perFrame(time, copies.frames));
        };
        const auto each = [&](const nvlink::CopyTime& time) {
            return ms(time.count
                ? std::optional(time.totalMs / static_cast<double>(time.count)) : std::nullopt);
        };
        heading("Copies per real frame");
        pairs({ "Send", total(copies.send) }, { "  into image", total(copies.sendLanding) });
        pairs({ "Return, sum", total(copies.giveBack) },
            { "  into image", total(copies.giveBackLanding) });
        pairs({ "  each frame", each(copies.giveBack) },
            { "  into image", each(copies.giveBackLanding) });
    }

    heading("GPU");
    const auto gpu = [&](std::string label, const std::string& pci, const nvlink::GpuLoad& load) {
        out.left(0, DIM, std::move(label) + " " + shortPci(pci));
        out.right(end - 18.0, BRIGHT, show(number(load.percent, 0, " %")));
        out.right(end - 10.0, BRIGHT, show(number(load.watts, 0, " W")));
        out.right(end, BRIGHT, show(number(load.graphicsMhz, 0, " MHz")));
        out.next();
    };
    const nvlink::GpuLoad unknown{};
    if (setup.transport == "single") {
        gpu("Game+LSFG", setup.gamePci, snapshot ? snapshot->game : unknown);
    } else {
        gpu("Game", setup.gamePci, snapshot ? snapshot->game : unknown);
        gpu("LSFG", setup.generatorPci, snapshot ? snapshot->generator : unknown);
    }
    return page;
}

std::optional<Placement> hud::place(const Options& options, const Page& page,
        uint32_t width, uint32_t height) {
    int cell = std::max(MIN_CELL, static_cast<int>(std::lround(
        static_cast<double>(height) / LINES_PER_IMAGE * options.scale)));
    for (; cell >= MIN_CELL; --cell) {
        const int padding = cell / 2;
        const int margin = cell / 2;
        const auto w = static_cast<uint32_t>(static_cast<int>(page.columns) * cellWidth(cell) + 2 * padding);
        const auto h = static_cast<uint32_t>(
            static_cast<int>(std::ceil(page.rows * static_cast<double>(cell))) + 2 * padding);
        const auto border = static_cast<uint32_t>(2 * margin);
        if (w + border > width || h + border > height) continue; // shrink until it fits

        const bool right = options.corner == Corner::TopRight || options.corner == Corner::BottomRight;
        const bool bottom = options.corner == Corner::BottomLeft || options.corner == Corner::BottomRight;
        return Placement{
            .x = right ? static_cast<int32_t>(width - w) - margin : margin,
            .y = bottom ? static_cast<int32_t>(height - h) - margin : margin,
            .width = w, .height = h, .cell = cell, .padding = padding
        };
    }
    return std::nullopt;
}

const Painter::Glyphs& Painter::glyphs(int height) {
    for (const auto& size : this->sizes)
        if (size.height == height) return size;

    auto& size = this->sizes.emplace_back();
    size.height = height;
    size.width = cellWidth(height);

    // every pixel averages the part of the original it covers, at least one pixel of it
    const auto weights = [](int position, int count, int source) {
        const double step = static_cast<double>(source) / count;
        const double half = std::max(step, 1.0) / 2.0;
        const double center = (position + 0.5) * step;
        std::vector<std::pair<int, double>> result{};
        for (int i = std::max(0, static_cast<int>(std::floor(center - half)));
                i < std::min(source, static_cast<int>(std::ceil(center + half))); ++i) {
            const double part = std::min(center + half, i + 1.0) - std::max(center - half, static_cast<double>(i));
            if (part > 0.0) result.emplace_back(i, part / (2.0 * half));
        }
        return result;
    };

    for (size_t glyph = 0; glyph < size.coverage.size(); ++glyph) {
        std::vector<uint8_t> original{};
        original.reserve(static_cast<size_t>(GLYPH_WIDTH) * GLYPH_HEIGHT);
        const auto& runs = GLYPHS[glyph];
        for (size_t i = 0; i + 1 < runs.size(); i += 2)
            original.insert(original.end(), static_cast<size_t>(runs[i + 1] - ' '),
                static_cast<uint8_t>((runs[i] - 'a') * 17));
        original.resize(static_cast<size_t>(GLYPH_WIDTH) * GLYPH_HEIGHT);

        auto& coverage = size.coverage.at(glyph);
        coverage.reserve(static_cast<size_t>(size.width) * static_cast<size_t>(height));
        for (int y = 0; y < height; ++y) {
            const auto rows = weights(y, height, GLYPH_HEIGHT);
            for (int x = 0; x < size.width; ++x) {
                double sum{};
                for (const auto& [column, across] : weights(x, size.width, GLYPH_WIDTH))
                    for (const auto& [row, down] : rows)
                        sum += across * down * original.at(static_cast<size_t>(row * GLYPH_WIDTH + column));
                coverage.push_back(static_cast<uint8_t>(std::lround(std::min(sum, 255.0))));
            }
        }
    }
    return size;
}

void Painter::paint(const Page& page, const Placement& placement, std::vector<uint8_t>& pixels) {
    const auto order = [this](Color color) {
        if (this->bgra) std::swap(color.r, color.b);
        return std::array<uint8_t, 4>{ color.r, color.g, color.b, 255 };
    };

    const auto background = order(BACKGROUND);
    pixels.resize(size_t{4} * placement.width * placement.height);
    for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = background.at(i % 4);

    const int advance = cellWidth(placement.cell);
    for (const auto& text : page.texts) {
        const auto& font = this->glyphs(static_cast<int>(std::lround(placement.cell * text.size)));
        const auto color = order(text.color);
        const int top = placement.padding + static_cast<int>(std::lround(text.row * placement.cell));
        for (size_t i = 0; i < text.text.size(); ++i) {
            const char c = text.text[i];
            if (c <= ' ' || c > '~') continue;
            const auto& coverage = font.coverage.at(static_cast<size_t>(c - ' '));
            // positions come from the grid, so columns line up at every size
            const int left = placement.padding + static_cast<int>(std::lround(
                (text.column + static_cast<double>(i) * text.size) * advance));
            for (int y = 0; y < font.height; ++y) {
                for (int x = 0; x < font.width; ++x) {
                    const int px = left + x;
                    const int py = top + y;
                    if (px < 0 || py < 0 || px >= static_cast<int>(placement.width)
                            || py >= static_cast<int>(placement.height))
                        continue;
                    const int alpha = coverage[static_cast<size_t>(y * font.width + x)];
                    if (!alpha) continue;
                    auto* pixel = &pixels[4 * (static_cast<size_t>(py) * placement.width
                        + static_cast<size_t>(px))];
                    for (size_t channel = 0; channel < 3; ++channel)
                        pixel[channel] = static_cast<uint8_t>((pixel[channel] * (255 - alpha)
                            + color.at(channel) * alpha + 127) / 255);
                }
            }
        }
    }
}
