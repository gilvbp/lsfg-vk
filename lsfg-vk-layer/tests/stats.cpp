/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "stats.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <locale>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace lsfgvk;
using namespace lsfgvk::layer::stats;

namespace {
    int failures{};

    void check(bool ok, const std::string& what) {
        if (ok) return;
        ++failures;
        std::cerr << "FAILED: " << what << '\n';
    }
    void near(std::optional<double> value, double expected, const std::string& what) {
        check(value && std::abs(*value - expected) < 1e-3,
            what + ": expected " + std::to_string(expected) + ", got "
                + (value ? std::to_string(*value) : "nothing"));
    }

    Sample frame(double intervalMs, uint32_t generated = 1) {
        return { .intervalMs = intervalMs, .gameMs = 1.0, .layerMs = 4.0, .previousMs = 1.0,
            .acquireMs = 1.5, .presentMs = 0.5, .generated = generated, .presented = true };
    }
    Period frames(size_t count, double intervalMs) {
        Period period{};
        for (size_t i = 0; i < count; ++i) period.add(frame(intervalMs));
        return period;
    }

    std::vector<std::string> split(const std::string& line) {
        std::vector<std::string> cells{};
        std::string cell{};
        bool quoted{};
        for (size_t i = 0; i < line.size(); ++i) {
            const char c = line.at(i);
            if (quoted && c == '"' && i + 1 < line.size() && line.at(i + 1) == '"') {
                cell += '"';
                ++i;
            } else if (c == '"') {
                quoted = !quoted;
            } else if ((c == ',' && !quoted) || c == '\n') {
                cells.push_back(cell);
                cell.clear();
            } else {
                cell += c;
            }
        }
        return cells;
    }
    std::map<std::string, std::string> row(const Period& period, const Identity& identity = {},
            std::optional<uint64_t> window = 1) {
        const auto names = split(csvHeader());
        const auto cells = split(csvRow("window", identity, window, 1234, period));
        check(names.size() == cells.size(), "a row has as many cells as the header");
        std::map<std::string, std::string> out{};
        for (size_t i = 0; i < std::min(names.size(), cells.size()); ++i)
            out[names.at(i)] = cells.at(i);
        check(out.size() == names.size(), "column names are unique");
        return out;
    }
    std::string read(const std::filesystem::path& path) {
        std::ifstream in(path);
        return { std::istreambuf_iterator<char>(in), {} };
    }

    void percentiles() {
        auto period = frames(100, 20.0); // unsorted on purpose
        period.merge(frames(100, 10.0));
        auto f = figures(period);
        near(f.p95, 20.0, "p95 of 100x10 and 100x20");
        near(f.p99, 20.0, "p99 of 100x10 and 100x20");
        near(f.low, 50.0, "1% low of 100x10 and 100x20");

        // rank ceil(p * n) and nothing next to it
        Period ramp{};
        for (int i = 200; i >= 1; --i) ramp.add(frame(i));
        f = figures(ramp);
        near(f.p95, 190.0, "p95 of 1..200");
        near(f.p99, 198.0, "p99 of 1..200");
        near(f.low, 1000.0 / 199.5, "1% low of 1..200 averages 199 and 200");

        Period odd{};
        for (int i = 1; i <= 101; ++i) odd.add(frame(i));
        f = figures(odd);
        near(f.p95, 96.0, "p95 of 1..101");
        near(f.p99, 100.0, "p99 of 1..101");
        near(f.low, 1000.0 / 100.5, "1% low of 1..101 uses two intervals");

        // not the inverse of the p99
        auto spike = frames(99, 10.0);
        spike.add(frame(100.0));
        f = figures(spike);
        near(f.p99, 10.0, "p99 ignores a single spike in 100");
        near(f.low, 10.0, "1% low is the spike");

        near(figures(frames(1, 7.0)).p99, 7.0, "p99 of one interval");
        check(!figures(frames(99, 10.0)).low, "no 1% low with 99 intervals");
        check(figures(frames(100, 10.0)).low.has_value(), "1% low with 100 intervals");
    }

    void rates() {
        // multiplier 3 that was not always reached: observed frames count
        Period period{ .seconds = 2.0 };
        for (int i = 0; i < 100; ++i) period.add(frame(20.0, i < 50 ? 2 : 1));
        const auto f = figures(period);
        near(f.realFps, 50.0, "real fps");
        near(f.generatedFps, 75.0, "generated fps");
        near(f.totalFps, 125.0, "total fps");
    }

    void emptyWindow() {
        const Period empty{ .seconds = 2.0 };
        const auto f = figures(empty);
        near(f.realFps, 0.0, "no frames are zero fps");
        check(!f.p95 && !f.p99 && !f.low, "no frames have no percentiles");
        check(!figures(Period{}).realFps, "no time has no fps");
        const auto cells = row(empty);
        for (const char* name : { "interval_avg_ms", "interval_p95_ms", "interval_worst_ms",
                "real_1pct_low_fps", "game_avg_ms", "layer_avg_ms", "other_avg_ms",
                "generation_avg_ms", "copy_samples", "send_ms_per_real_frame", "return_copies",
                "sent_bytes", "nvlink_game_tx_bytes_all_processes", "lost_copy_samples" })
            check(cells.at(name).empty(), std::string(name) + " is empty without data");
        check(cells.at("real_frames") == "0", "no frames are counted as 0");
        check(logLine("stats", empty).find("nan") == std::string::npos, "no nan in the log");
    }

    void intervals() {
        Period period{};
        period.add(frame(-1.0)); // first frame of a swapchain
        period.add(frame(0.0));
        period.add(frame(std::nan("")));
        check(period.real == 3 && period.interval.count == 0, "invalid intervals are left out");

        period.add(frame(800.0));
        period.add(frame(10.0));
        check(period.interruptions == 1, "a long interval is an interruption");
        near(period.interruptionMs, 800.0, "time of interruptions");
        near(figures(period).p99, 800.0, "interruptions stay in the percentiles");

        Sample failed = frame(10.0);
        failed.presented = false;
        period.add(failed);
        check(period.failed == 1 && period.real == 5 && period.interval.count == 2,
            "failed calls are neither frames nor intervals");
    }

    void summary() {
        // 1% low windows of their own: 10 ms and 20 ms. the average would be 75 fps
        Period first = frames(300, 10.0);
        first.seconds = 3.0;
        Period second = frames(100, 20.0);
        second.seconds = 2.0;
        Period total{};
        total.merge(first);
        total.merge(second);
        const auto f = figures(total);
        near(f.realFps, 80.0, "fps of a summary weighs windows by time");
        near(f.p95, 20.0, "p95 of a summary uses all intervals");
        near(f.low, 50.0, "1% low of a summary uses all intervals");
        near(total.interval.average(), 12.5, "average of a summary");

        // too short on their own, enough together
        Period many{};
        for (int i = 0; i < 4; ++i) many.merge(frames(30, 10.0));
        near(figures(many).low, 100.0, "1% low over several short windows");
    }

    void copies() {
        Period period{};
        period.copies.emplace();
        period.copies->frames = 2;
        period.copies->lost = 1;
        for (const double ms : { 0.6, 0.8 }) period.copies->send.add(ms);
        for (const double ms : { 0.5, 0.7, 0.5, 0.7 }) period.copies->giveBack.add(ms);
        period.sentBytes = 100;
        period.returnedBytes = 200;
        Period total{};
        total.merge(period);
        total.merge(period);
        const auto cells = row(total);
        check(cells.at("send_ms_per_real_frame") == "0.7000", "send per real frame");
        check(cells.at("return_ms_per_real_frame") == "1.2000", "return per real frame");
        check(cells.at("return_ms_per_copy") == "0.6000", "return per copy");
        check(cells.at("return_copies") == "8", "number of returns");
        check(cells.at("copy_samples") == "4", "measured frames");
        check(cells.at("lost_copy_samples") == "2", "lost copy samples");
        check(cells.at("sent_bytes") == "200" && cells.at("returned_bytes") == "400", "bytes");
    }

    void csv() {
        // a game with a decimal comma
        struct Comma : std::numpunct<char> {
            char do_decimal_point() const override { return ','; }
            char do_thousands_sep() const override { return '.'; }
            std::string do_grouping() const override { return "\3"; }
        };
        const std::locale old = std::locale::global(std::locale(std::locale::classic(), new Comma));
        Period period = frames(2000, 1.5);
        period.seconds = 3.0;
        const auto cells = row(period, { .run = "a,\"b\"", .swapchain = 7, .width = 3840,
            .height = 2160, .format = "rgba8", .multiplier = 2, .transport = "nvlink",
            .gamePci = "0000:41:00.0", .generatorPci = "0000:83:00.0" });
        const auto text = logLine("stats", period);
        std::locale::global(old);

        check(cells.at("interval_avg_ms") == "1.5000", "decimal point in any locale");
        check(cells.at("real_frames") == "2000", "no thousands separator");
        check(text.find("666.7 real") != std::string::npos, "log in any locale");
        check(cells.at("run_id") == "a,\"b\"", "text is quoted");
        check(cells.at("width_px") == "3840" && cells.at("game_pci") == "0000:41:00.0"
            && cells.at("end_unix_ms") == "1234", "identity");
        check(row(period, {}, std::nullopt).at("window").empty(), "a summary has no window");
    }

    void files() {
        namespace fs = std::filesystem;
        const fs::path dir = fs::temp_directory_path() / ("lsfg-vk-stats-" + std::to_string(getpid()));
        fs::create_directory(dir);

        // several processes, one header, whole rows
        const std::string path = dir / "shared.csv";
        const std::string line = csvRow("window", {}, 1, 1, frames(5, 10.0));
        std::vector<pid_t> children{};
        for (int i = 0; i < 4; ++i) {
            const pid_t child = fork();
            if (child == 0) {
                CsvFile file(path);
                for (int k = 0; k < 200; ++k) file.append(line);
                _exit(0);
            }
            children.push_back(child);
        }
        for (const pid_t child : children) waitpid(child, nullptr, 0);
        std::istringstream in(read(path));
        std::string text{};
        size_t headers{};
        size_t rows{};
        bool firstIsHeader{};
        while (std::getline(in, text)) {
            text += '\n';
            if (text == csvHeader()) { headers++; firstIsHeader = !rows; }
            else if (text == line) rows++;
            else check(false, "a row was torn apart");
        }
        check(headers == 1 && firstIsHeader && rows == 800, "processes share a file");

        std::ofstream(dir / "other.csv") << "keep,this\n";
        CsvFile(dir / "other.csv").append(line);
        check(read(dir / "other.csv") == "keep,this\n", "a foreign file is left alone");

        // none of these may throw, hang or end the process
        CsvFile(dir / "missing" / "x.csv").append(line);
        CsvFile("/dev/full").append(line);
        const std::string pipe = dir / "pipe";
        check(mkfifo(pipe.c_str(), 0600) == 0, "mkfifo");
        CsvFile(pipe).append(line);

        fs::remove_all(dir);
    }

    void ring() {
        auto small = std::make_unique<Ring<int, 4>>();
        for (int i = 0; i < 4; ++i) check(small->push(i), "the ring takes four values");
        check(!small->push(4), "a full ring refuses values");
        check(small->pop() == 0 && small->push(5), "room after taking one out");

        auto shared = std::make_unique<Ring<uint64_t, 64>>();
        constexpr uint64_t COUNT{200000};
        std::thread writer([&shared]() {
            for (uint64_t i = 0; i < COUNT;)
                if (shared->push(i)) ++i;
                else std::this_thread::yield();
        });
        bool ordered{true};
        for (uint64_t i = 0; i < COUNT;)
            if (const auto value = shared->pop()) ordered &= *value == i++;
            else std::this_thread::yield();
        writer.join();
        check(ordered && !shared->pop(), "values cross threads in order");
    }
}

int main() {
    percentiles();
    rates();
    emptyWindow();
    intervals();
    summary();
    copies();
    csv();
    files();
    ring();
    std::cout << (failures ? "FAIL" : "PASS") << '\n';
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
