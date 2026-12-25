/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "stats.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <locale>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace lsfgvk;
using namespace lsfgvk::layer;
using namespace lsfgvk::layer::stats;

void Series::add(double ms) {
    this->sum += ms;
    this->worst = std::max(this->worst, ms);
    ++this->count;
}

void Series::merge(const Series& other) {
    this->sum += other.sum;
    this->worst = std::max(this->worst, other.worst);
    this->count += other.count;
}

std::optional<double> Series::average() const {
    if (!this->count) return std::nullopt;
    return this->sum / static_cast<double>(this->count);
}

std::optional<double> stats::percentile(std::span<const float> sorted, size_t percent) {
    if (sorted.empty()) return std::nullopt;
    // integers, because 0.95 * n may end up right above a whole number
    const size_t rank = std::clamp((percent * sorted.size() + 99) / 100, size_t{1}, sorted.size());
    return static_cast<double>(sorted[rank - 1]);
}

std::optional<double> stats::onePercentLow(std::span<const float> sorted) {
    if (sorted.size() < LOW_SAMPLES) return std::nullopt;
    const auto longest = sorted.last((sorted.size() + 99) / 100);
    double sum{};
    for (const float interval : longest) sum += static_cast<double>(interval);
    return 1000.0 * static_cast<double>(longest.size()) / sum;
}

void Period::add(const Sample& sample) {
    ++this->calls;
    this->generated += sample.generated;
    this->layer.add(sample.layerMs);
    this->previous.add(sample.previousMs);
    this->acquire.add(sample.acquireMs);
    this->present.add(sample.presentMs);
    if (sample.gameMs >= 0.0)
        this->game.add(sample.gameMs);
    if (!sample.presented) {
        ++this->failed;
        return;
    }

    ++this->real;
    if (!std::isfinite(sample.intervalMs) || sample.intervalMs <= 0.0) return;
    this->interval.add(sample.intervalMs);
    if (sample.intervalMs >= INTERRUPTION_MS) {
        ++this->interruptions;
        this->interruptionMs += sample.intervalMs;
    }
    if (this->intervals.size() < MAX_INTERVALS)
        this->intervals.push_back(static_cast<float>(sample.intervalMs));
    else
        ++this->unkeptIntervals;
}

namespace {
    template<typename T>
    void mergeOptional(std::optional<T>& into, const std::optional<T>& from) {
        if (from) into = into.value_or(T{}) + *from;
    }
}

void Period::merge(const Period& other) {
    this->seconds += other.seconds;
    this->calls += other.calls;
    this->real += other.real;
    this->generated += other.generated;
    this->failed += other.failed;
    this->lostSamples += other.lostSamples;
    const size_t kept = std::min(other.intervals.size(), MAX_INTERVALS - this->intervals.size());
    this->intervals.insert(this->intervals.end(), other.intervals.begin(),
        other.intervals.begin() + static_cast<std::ptrdiff_t>(kept));
    this->unkeptIntervals += other.unkeptIntervals + other.intervals.size() - kept;
    this->interval.merge(other.interval);
    this->interruptions += other.interruptions;
    this->interruptionMs += other.interruptionMs;
    this->game.merge(other.game);
    this->layer.merge(other.layer);
    this->previous.merge(other.previous);
    this->acquire.merge(other.acquire);
    this->present.merge(other.present);
    this->generation.merge(other.generation);
    this->lostGenerations += other.lostGenerations;
    if (other.copies) {
        if (!this->copies) this->copies.emplace();
        this->copies->merge(*other.copies);
    }
    mergeOptional(this->sentBytes, other.sentBytes);
    mergeOptional(this->returnedBytes, other.returnedBytes);
    mergeOptional(this->gameTxBytes, other.gameTxBytes);
    mergeOptional(this->generatorTxBytes, other.generatorTxBytes);
}

Figures stats::figures(const Period& period) {
    Figures figures{};
    if (period.seconds > 0.0) {
        figures.realFps = static_cast<double>(period.real) / period.seconds;
        figures.generatedFps = static_cast<double>(period.generated) / period.seconds;
        figures.totalFps = static_cast<double>(period.real + period.generated) / period.seconds;
    }
    auto sorted = period.intervals;
    std::ranges::sort(sorted);
    figures.p95 = percentile(sorted, 95);
    figures.p99 = percentile(sorted, 99);
    figures.low = onePercentLow(sorted);
    return figures;
}

namespace {
    /// time of a present call that is not one of the known parts
    std::optional<double> other(const Period& period) {
        const auto layer = period.layer.average();
        if (!layer) return std::nullopt;
        return std::max(0.0, *layer - *period.previous.average() - *period.acquire.average()
            - *period.present.average());
    }

    std::optional<double> perFrame(const nvlink::CopyTime& time, uint64_t frames) {
        if (!frames) return std::nullopt;
        return time.totalMs / static_cast<double>(frames);
    }

    /// text stream that ignores the locale of the game
    std::ostringstream plainStream() {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << std::fixed;
        return out;
    }
}

std::string stats::logLine(std::string_view title, const Period& period) {
    const auto f = figures(period);
    auto out = plainStream();
    const auto number = [&out](const std::optional<double>& value, int digits = 2) {
        if (value) out << std::setprecision(digits) << *value;
        else out << "n/a";
    };

    out << "lsfg-vk: " << title << ": ";
    number(f.realFps, 1);
    out << " real + ";
    number(f.generatedFps, 1);
    out << " generated = ";
    number(f.totalFps, 1);
    out << " fps | frame ";
    number(period.interval.average());
    out << " ms (p95 ";
    number(f.p95);
    out << ", p99 ";
    number(f.p99);
    out << ", worst ";
    number(period.interval.count ? std::optional(period.interval.worst) : std::nullopt);
    out << ") | 1% low ";
    number(f.low, 1);
    out << (f.low ? " fps (" : " (") << period.interval.count << " intervals) | game ";
    number(period.game.average());
    out << " ms | layer ";
    number(period.layer.average());
    out << " ms: previous ";
    number(period.previous.average());
    out << ", acquire ";
    number(period.acquire.average());
    out << ", present ";
    number(period.present.average());
    out << ", other ";
    number(other(period));
    out << " | generation ";
    number(period.generation.average());
    if (period.generation.count) {
        out << " ms (worst ";
        number(period.generation.worst);
        out << ")";
    }
    if (period.copies) {
        const auto& copies = *period.copies;
        out << " | copies: send ";
        number(perFrame(copies.send, copies.frames));
        out << " + ";
        number(perFrame(copies.sendLanding, copies.frames));
        out << ", return ";
        number(perFrame(copies.giveBack, copies.frames));
        out << " + ";
        number(perFrame(copies.giveBackLanding, copies.frames));
        out << " ms";
    }
    if (period.interruptions) {
        out << " | " << period.interruptions << " interruptions, ";
        number(period.interruptionMs, 0);
        out << " ms";
    }
    const uint64_t lost = period.lostSamples + period.lostGenerations
        + (period.copies ? period.copies->lost : 0);
    if (lost)
        out << " | " << lost << " samples lost";
    out << '\n';
    return out.str();
}

namespace {
    std::string quote(const std::string& text) {
        if (text.find_first_of(",\"\r\n") == std::string::npos) return text;
        std::string out{"\""};
        for (const char c : text) {
            if (c == '"') out += '"';
            out += c;
        }
        return out + '"';
    }

    /// columns in order. names and values are kept together so that they cannot drift
    std::vector<std::pair<std::string_view, std::string>> columns(std::string_view record,
            const Identity& id, std::optional<uint64_t> window, int64_t endUnixMs,
            const Period& period) {
        const auto num = [](const std::optional<double>& value, int digits = 4) -> std::string {
            if (!value) return {};
            auto out = plainStream();
            out << std::setprecision(digits) << *value;
            return out.str();
        };
        const auto integer = [](uint64_t value) { return std::to_string(value); };
        const auto worst = [&num](const Series& series) {
            return series.count ? num(series.worst) : std::string{};
        };

        const auto f = figures(period);
        const bool timed = period.copies.has_value();
        const nvlink::CopyTimes copies = period.copies.value_or(nvlink::CopyTimes{});
        const auto copy = [&](const nvlink::CopyTime& time) {
            return num(perFrame(time, copies.frames));
        };

        return {
            { "record", std::string(record) },
            { "run_id", quote(id.run) },
            { "swapchain_id", integer(id.swapchain) },
            { "window", window ? integer(*window) : std::string{} },
            { "end_unix_ms", std::to_string(endUnixMs) },
            { "duration_s", num(period.seconds) },
            { "width_px", integer(id.width) },
            { "height_px", integer(id.height) },
            { "format", quote(id.format) },
            { "multiplier", integer(id.multiplier) },
            { "transport", quote(id.transport) },
            { "game_pci", quote(id.gamePci) },
            { "generator_pci", quote(id.generatorPci) },
            { "real_frames", integer(period.real) },
            { "generated_frames", integer(period.generated) },
            { "failed_presents", integer(period.failed) },
            { "real_fps", num(f.realFps) },
            { "generated_fps", num(f.generatedFps) },
            { "total_fps", num(f.totalFps) },
            { "interval_samples", integer(period.interval.count) },
            { "interval_avg_ms", num(period.interval.average()) },
            { "interval_p95_ms", num(f.p95) },
            { "interval_p99_ms", num(f.p99) },
            { "interval_worst_ms", worst(period.interval) },
            { "real_1pct_low_fps", num(f.low) },
            { "interruptions", integer(period.interruptions) },
            { "interruption_ms", num(period.interruptionMs) },
            { "game_avg_ms", num(period.game.average()) },
            { "layer_avg_ms", num(period.layer.average()) },
            { "previous_avg_ms", num(period.previous.average()) },
            { "acquire_avg_ms", num(period.acquire.average()) },
            { "present_avg_ms", num(period.present.average()) },
            { "other_avg_ms", num(other(period)) },
            { "generation_samples", integer(period.generation.count) },
            { "generation_avg_ms", num(period.generation.average()) },
            { "generation_worst_ms", worst(period.generation) },
            { "copy_samples", timed ? integer(copies.frames) : std::string{} },
            { "send_ms_per_real_frame", copy(copies.send) },
            { "send_landing_ms_per_real_frame", copy(copies.sendLanding) },
            { "return_ms_per_real_frame", copy(copies.giveBack) },
            { "return_landing_ms_per_real_frame", copy(copies.giveBackLanding) },
            { "return_ms_per_copy", num(perFrame(copies.giveBack, copies.giveBack.count)) },
            { "return_copies", timed ? integer(copies.giveBack.count) : std::string{} },
            { "sent_bytes", period.sentBytes ? integer(*period.sentBytes) : std::string{} },
            { "returned_bytes", period.returnedBytes ? integer(*period.returnedBytes) : std::string{} },
            { "nvlink_game_tx_bytes_all_processes", num(period.gameTxBytes, 0) },
            { "nvlink_generator_tx_bytes_all_processes", num(period.generatorTxBytes, 0) },
            { "lost_frame_samples", integer(period.lostSamples) },
            { "lost_generation_samples", integer(period.lostGenerations) },
            { "lost_copy_samples", timed ? integer(copies.lost) : std::string{} },
            { "intervals_beyond_percentiles", integer(period.unkeptIntervals) },
        };
    }
}

std::string stats::csvHeader() {
    std::string line{};
    for (const auto& [name, value] : columns("", {}, std::nullopt, 0, {})) {
        if (!line.empty()) line += ',';
        line += name;
    }
    return line + '\n';
}

std::string stats::csvRow(std::string_view record, const Identity& identity,
        std::optional<uint64_t> window, int64_t endUnixMs, const Period& period) {
    std::string line{};
    bool first{true};
    for (const auto& [name, value] : columns(record, identity, window, endUnixMs, period)) {
        if (!first) line += ',';
        first = false;
        line += value;
    }
    return line + '\n';
}

CsvFile::CsvFile(std::string path) : path(std::move(path)) {
    if (const std::string reason = this->prepare(); !reason.empty())
        this->fail(reason);
}

std::string CsvFile::prepare() {
    // non-blocking: opening a pipe nobody reads from must not hang the thread
    this->fd = open(this->path.c_str(), // NOLINT (vararg)
        O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC | O_NONBLOCK, 0644);
    if (this->fd < 0)
        return std::strerror(errno);

    // games start several processes, only one of them may write the header
    if (flock(this->fd, LOCK_EX) != 0)
        return std::strerror(errno);
    struct stat info{};
    if (fstat(this->fd, &info) != 0)
        return std::strerror(errno);
    if (!S_ISREG(info.st_mode))
        return "not a regular file";

    const std::string header = csvHeader();
    if (info.st_size == 0) {
        this->append(header);
    } else {
        std::string existing(header.size(), '\0');
        if (pread(this->fd, existing.data(), existing.size(), 0)
                != static_cast<ssize_t>(existing.size()) || existing != header)
            return "the file exists and has other columns";
    }
    if (this->fd >= 0) // unless the header failed already
        flock(this->fd, LOCK_UN);
    return {};
}

CsvFile::~CsvFile() {
    if (this->fd >= 0) close(this->fd);
}

void CsvFile::append(const std::string& row) {
    if (this->fd < 0) return;
    // a single write keeps rows of different processes apart
    const ssize_t written = write(this->fd, row.data(), row.size());
    if (written != static_cast<ssize_t>(row.size()))
        this->fail(written < 0 ? std::strerror(errno) : "the row was cut off");
}

void CsvFile::fail(const std::string& reason) {
    std::cerr << "lsfg-vk: stats: not writing to '" + this->path + "': " + reason + "\n";
    if (this->fd >= 0) close(this->fd);
    this->fd = -1;
}
