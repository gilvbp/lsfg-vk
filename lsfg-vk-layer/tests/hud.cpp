/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "hud.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <locale>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace lsfgvk;
using namespace lsfgvk::layer;
using namespace lsfgvk::layer::hud;

namespace {
    int failures{};

    void check(bool ok, const std::string& what) {
        if (ok) return;
        ++failures;
        std::cerr << "FAILED: " << what << '\n';
    }

    Setup setup(const std::string& transport = "nvlink") {
        return { .width = 3840, .height = 2160, .format = "rgba8", .multiplier = 3, .flowScale = 0.75,
            .transport = transport, .confirmed = true, .copiesTimed = transport == "nvlink",
            .gamePci = "0000:41:00.0", .generatorPci = "0000:83:00.0" };
    }

    /// 77 real frames and only 152 generated ones, two less than the multiplier promises
    Snapshot snapshot() {
        Snapshot result{};
        auto& window = result.window;
        window.seconds = 2.0;
        for (int i = 0; i < 77; ++i)
            window.add({ .intervalMs = 26.0, .gameMs = 1.0, .layerMs = 25.0, .previousMs = 20.0,
                .acquireMs = 3.0, .presentMs = 0.5, .generated = i ? 2U : 0U, .presented = true });
        window.generation.add(7.04);
        nvlink::CopyTimes copies{ .frames = 2 };
        for (int i = 0; i < 2; ++i) copies.send.add(0.67);
        for (int i = 0; i < 4; ++i) copies.giveBack.add(0.64); // multiplier 3 returns two
        window.copies = copies;
        result.game = { .percent = 97.0, .watts = 341.6, .graphicsMhz = 1905.0 };
        return result;
    }

    bool shows(const Page& page, const std::string& text) {
        return std::ranges::any_of(page.texts, [&text](const Text& t) { return t.text == text; });
    }

    void parsing() {
        check(parse(nullptr, nullptr, nullptr).mode == Mode::Off, "unset is off");
        check(parse("", "x", "x").mode == Mode::Off, "empty is off");
        check(parse("0", "x", "x").complaints.empty(), "nothing is checked while off");
        check(parse("1", nullptr, nullptr).mode == Mode::Compact, "1 is compact");
        check(parse("full", nullptr, nullptr).mode == Mode::Full, "full is full");
        const auto unknown = parse("yes", nullptr, nullptr);
        check(unknown.mode == Mode::Off && unknown.complaints.size() == 1, "unknown modes stay off");

        const auto standard = parse("1", nullptr, nullptr);
        check(standard.corner == Corner::TopLeft && standard.scale == 1.0, "defaults");
        check(parse("1", "top-right", nullptr).corner == Corner::TopRight, "top-right");
        check(parse("1", "bottom-left", nullptr).corner == Corner::BottomLeft, "bottom-left");
        check(parse("1", "bottom-right", nullptr).corner == Corner::BottomRight, "bottom-right");
        const auto middle = parse("1", "middle", nullptr);
        check(middle.corner == Corner::TopLeft && middle.complaints.size() == 1, "unknown corner");

        check(parse("1", nullptr, "1.5").scale == 1.5, "scale");
        check(parse("1", nullptr, "100").scale == 3.0, "large scales are limited");
        check(parse("1", nullptr, "0.01").scale == 0.5, "small scales are limited");
        for (const char* bad : { "1,5", "nan", "inf", "-1", "0", "2x", "big" }) {
            const auto options = parse("1", nullptr, bad);
            check(options.scale == 1.0 && options.complaints.size() == 1,
                std::string("invalid scale ") + bad);
        }
    }

    void figuresOnPages() {
        const auto values = snapshot();
        for (const Mode mode : { Mode::Compact, Mode::Full }) {
            const auto page = compose(mode, setup(), &values);
            check(shows(page, "38.5"), "real frames per second");
            check(shows(page, "76.0"), "generated frames are counted, not multiplied");
            check(shows(page, "114.5"), "the total is the sum of both counts");
            check(shows(page, "NVLink  3x  Flow 0.75"), "header");
        }
        const auto full = compose(Mode::Full, setup(), &values);
        check(shows(full, "0.67 ms"), "sending");
        check(shows(full, "1.28 ms"), "both returns of a real frame");
        check(shows(full, "0.64 ms"), "one return");
        check(shows(full, "97 %") && shows(full, "342 W") && shows(full, "1905 MHz"), "load");
        check(shows(full, "Game 41:00.0") && shows(full, "LSFG 83:00.0"), "pci addresses");
        check(shows(full, "1.50 ms"), "other");
        check(shows(compose(Mode::Compact, setup(), &values), "7.0 ms"), "generation is rounded");
    }

    void rounding() {
        Snapshot values{};
        values.window = { .seconds = 3.0, .real = 100, .generated = 100 };
        const auto page = compose(Mode::Compact, setup(), &values);
        // 33.3 + 33.3 would be 66.6
        check(shows(page, "33.3") && shows(page, "66.7"), "the total is rounded once");
    }

    void missingFigures() {
        const auto values = snapshot(); // 76 intervals are not enough for a 1% low
        check(shows(compose(Mode::Compact, setup(), &values), "N/A"), "1% low without enough frames");
        auto enough = values;
        enough.recentLow = 19.1;
        check(!shows(compose(Mode::Compact, setup(), &enough), "N/A"), "1% low of recent windows");
        check(shows(compose(Mode::Compact, setup(), &enough), "19.1 FPS"), "1% low value");

        const auto waiting = compose(Mode::Full, setup(), nullptr);
        check(shows(waiting, "Collecting..."), "first window");
        check(!shows(waiting, "N/A") && !shows(waiting, "0.0"), "no figures before there are any");

        auto unconfirmed = setup();
        unconfirmed.confirmed = false;
        check(shows(compose(Mode::Compact, unconfirmed, &values), "NVLink?  3x  Flow 0.75"), "route");
        check(shows(compose(Mode::Full, unconfirmed, &values), "route not confirmed"), "route in full");
        check(shows(compose(Mode::Compact, setup("dmabuf"), &values), "DMA-BUF  3x  Flow 0.75"), "dma-buf");

        const auto single = compose(Mode::Full, setup("single"), &values);
        check(shows(single, "Single GPU  3x  Flow 0.75"), "single");
        check(shows(single, "Game+LSFG 41:00.0"), "one gpu, one line");
        check(!shows(single, "Send"), "no copies on one gpu");
    }

    /// texts stay inside, never overlap, and the panel keeps its size
    void layout() {
        Snapshot extreme = snapshot();
        extreme.recentLow = 12345.6;
        for (auto* series : { &extreme.window.interval, &extreme.window.game, &extreme.window.layer,
                &extreme.window.previous, &extreme.window.generation })
            *series = { .sum = 1e7, .worst = 1e7, .count = 1 };
        extreme.window.real = 20000;
        extreme.window.generated = 60000;
        extreme.game = { .percent = 100.0, .watts = 1000.0, .graphicsMhz = 3000.0 };
        const auto usual = snapshot();
        const Snapshot nothing{};

        for (const auto& transport : { "single", "nvlink", "dmabuf" }) {
            for (const Mode mode : { Mode::Compact, Mode::Full }) {
                auto info = setup(transport);
                info.confirmed = false;
                const auto reference = compose(mode, info, nullptr);
                for (const Snapshot* values : std::array<const Snapshot*, 3>{ &usual, &extreme, &nothing }) {
                    const auto page = compose(mode, info, values);
                    check(page.columns == reference.columns && page.rows == reference.rows,
                        "the panel keeps its size");
                    for (const auto& a : page.texts) {
                        const auto end = [](const Text& t) {
                            return t.column + static_cast<double>(t.text.size()) * t.size;
                        };
                        check(a.column >= 0.0 && end(a) <= static_cast<double>(page.columns) + 1e-9
                            && a.row + a.size <= page.rows + 1e-9, "outside of the panel: " + a.text);
                        for (const auto& b : page.texts)
                            if (&a != &b && !a.text.empty() && !b.text.empty()
                                    && a.row < b.row + b.size && b.row < a.row + a.size
                                    && a.column < end(b) && b.column < end(a))
                                check(false, "overlap: " + a.text + " and " + b.text);
                    }
                }
            }
        }
    }

    void placement() {
        const auto values = snapshot();
        const auto page = compose(Mode::Full, setup(), &values);
        Options options{ .mode = Mode::Full };
        for (const auto& [width, height] : std::vector<std::pair<uint32_t, uint32_t>>{
                { 3840, 2160 }, { 1920, 1080 }, { 1280, 720 }, { 720, 1280 }, { 5120, 1440 } }) {
            for (const Corner corner : { Corner::TopLeft, Corner::TopRight, Corner::BottomLeft,
                    Corner::BottomRight }) {
                for (const double scale : { 0.5, 1.0, 3.0 }) {
                    options.corner = corner;
                    options.scale = scale;
                    const auto p = place(options, page, width, height);
                    check(p && p->x > 0 && p->y > 0 && p->x + static_cast<int>(p->width) < static_cast<int>(width)
                        && p->y + static_cast<int>(p->height) < static_cast<int>(height),
                        "panel inside of " + std::to_string(width) + "x" + std::to_string(height));
                }
            }
        }
        check(!place(options, page, 200, 100), "no panel on tiny images");
    }

    void painting() {
        const auto values = snapshot();
        const Options options{ .mode = Mode::Compact };
        const auto page = compose(Mode::Compact, setup(), &values);
        const auto where = place(options, page, 1920, 1080);
        if (!where) return check(false, "placement");
        std::vector<uint8_t> rgba{};
        std::vector<uint8_t> bgra{};
        Painter{false}.paint(page, *where, rgba);
        Painter painter{true};
        painter.paint(page, *where, bgra);
        check(rgba.size() == size_t{4} * where->width * where->height, "size of the pixels");
        bool swapped{true};
        bool opaque{true};
        size_t lit{};
        for (size_t i = 0; i < rgba.size(); i += 4) {
            swapped &= rgba[i] == bgra[i + 2] && rgba[i + 1] == bgra[i + 1] && rgba[i + 2] == bgra[i];
            opaque &= rgba[i + 3] == 255 && bgra[i + 3] == 255;
            lit += rgba[i + 1] > 128;
        }
        check(swapped, "blue and red are swapped");
        check(opaque, "opaque");
        check(lit > rgba.size() / 4 / 50, "there is text");

        auto again = bgra;
        painter.paint(compose(Mode::Compact, setup(), nullptr), *where, again);
        check(again != bgra, "new contents");
        painter.paint(page, *where, again);
        check(again == bgra, "nothing is left of earlier contents");
    }

    void mailbox() {
        Mailbox box{};
        check(!box.take(), "nothing was posted");
        std::array<int, 3> slots{};
        const auto post = [&](int value) { slots.at(box.writing()) = value; box.post(); };
        post(1);
        check(box.take() && slots.at(box.reading()) == 1, "first");
        check(!box.take() && slots.at(box.reading()) == 1, "stays until there is a new one");
        post(2);
        post(3);
        check(slots.at(box.reading()) == 1, "the slot in use is left alone");
        check(box.take() && slots.at(box.reading()) == 3, "old figures are dropped");
        check(!box.take(), "and do not come back");

        Mailbox other{}; // of another swapchain
        post(4);
        check(!other.take(), "swapchains do not share figures");
    }

    void mailboxThreads() {
        constexpr int LAST{200000};
        Mailbox box{};
        std::array<std::array<int, 64>, 3> slots{};
        std::thread writer([&]() {
            for (int i = 1; i <= LAST; ++i) {
                slots.at(box.writing()).fill(i);
                box.post();
            }
        });
        int last{};
        bool torn{};
        bool backwards{};
        while (last < LAST) {
            if (!box.take()) continue;
            const auto& slot = slots.at(box.reading());
            torn |= std::ranges::any_of(slot, [&slot](int v) { return v != slot.front(); });
            backwards |= slot.front() <= last;
            last = slot.front();
        }
        writer.join();
        check(!torn, "figures of different windows were mixed");
        check(!backwards, "older figures came after newer ones");
    }

    /// for looking at it: hud-test directory
    void images(const std::string& directory) {
        auto values = snapshot();
        values.recentLow = 19.1;
        values.generator = { .percent = 62.0, .watts = 288.0, .graphicsMhz = 1890.0 };
        for (const auto& [name, mode, height] : std::vector<std::tuple<std::string, Mode, uint32_t>>{
                { "compact-2160", Mode::Compact, 2160 }, { "full-2160", Mode::Full, 2160 },
                { "full-1080", Mode::Full, 1080 }, { "collecting-1080", Mode::Full, 1080 } }) {
            const auto page = compose(mode, setup(), name.starts_with("coll") ? nullptr : &values);
            const auto where = place({ .mode = mode }, page, height * 16 / 9, height);
            std::vector<uint8_t> pixels{};
            Painter{false}.paint(page, *where, pixels);
            std::ofstream file(directory + "/" + name + ".ppm", std::ios::binary);
            file << "P6\n" << where->width << ' ' << where->height << "\n255\n";
            for (size_t i = 0; i < pixels.size(); ++i)
                if (i % 4 != 3) file.put(static_cast<char>(pixels[i]));
        }
    }
}

int main(int argc, char** argv) {
    // a game with a decimal comma
    struct Comma : std::numpunct<char> {
        [[nodiscard]] char do_decimal_point() const override { return ','; }
    };
    std::locale::global(std::locale(std::locale::classic(), new Comma));

    parsing();
    figuresOnPages();
    rounding();
    missingFigures();
    layout();
    placement();
    painting();
    mailbox();
    mailboxThreads();
    if (argc > 1) images(argv[1]);

    if (!failures) std::cout << "all hud tests passed\n";
    return failures ? 1 : 0;
}
