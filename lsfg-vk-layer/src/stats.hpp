/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "lsfg-vk-nvlink/timing.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// calculations and formats of the telemetry, free of threads, vulkan and cuda
namespace lsfgvk::layer::stats {

    /// intervals this long are reported as interruptions, but never left out
    constexpr double INTERRUPTION_MS{500.0};
    /// intervals required for a 1% low
    constexpr size_t LOW_SAMPLES{100};
    /// intervals kept per swapchain for exact percentiles, about 8 hours at 144 fps
    constexpr size_t MAX_INTERVALS{size_t{1} << 22};

    /// queue between exactly one writer and one reader, neither allocates nor waits
    template<typename T, size_t N>
    class Ring {
    public:
        /// @return false if the queue is full
        bool push(const T& value) {
            const size_t at = this->head.load(std::memory_order_relaxed);
            if (at - this->tail.load(std::memory_order_acquire) == N) return false;
            this->values[at % N] = value;
            this->head.store(at + 1, std::memory_order_release);
            return true;
        }
        std::optional<T> pop() {
            const size_t at = this->tail.load(std::memory_order_relaxed);
            if (at == this->head.load(std::memory_order_acquire)) return std::nullopt;
            const T value = this->values[at % N];
            this->tail.store(at + 1, std::memory_order_release);
            return value;
        }
    private:
        std::array<T, N> values{};
        alignas(64) std::atomic<size_t> head{};
        alignas(64) std::atomic<size_t> tail{};
    };

    /// one present call, times in milliseconds
    struct Sample {
        double intervalMs{-1.0}; ///< since the start of the last real frame, negative if there is none
        double gameMs{-1.0};     ///< since the end of the last call, negative if there is none
        double layerMs{};
        double previousMs{};
        double acquireMs{};
        double presentMs{};
        uint32_t generated{};    ///< generated frames handed to the driver
        bool presented{};        ///< whether the real frame was handed to the driver
    };

    /// average and worst case of a duration
    struct Series {
        double sum{};
        double worst{};
        uint64_t count{};

        void add(double ms);
        void merge(const Series& other);
        [[nodiscard]] std::optional<double> average() const;
    };

    /// value at the rank ceil(percent / 100 * n), counted from one
    /// @param sorted ascending values
    std::optional<double> percentile(std::span<const float> sorted, size_t percent);

    /// 1000 / average of the ceil(n / 100) longest intervals
    /// @param sorted ascending intervals in milliseconds
    /// @return frames per second, nullopt below LOW_SAMPLES intervals
    std::optional<double> onePercentLow(std::span<const float> sorted);

    /// everything observed during a period of time
    struct Period {
        double seconds{};
        uint64_t calls{};
        uint64_t real{};
        uint64_t generated{};
        uint64_t failed{};       ///< calls that did not present the real frame
        uint64_t lostSamples{};
        std::vector<float> intervals;
        uint64_t unkeptIntervals{}; ///< beyond MAX_INTERVALS, missing in the percentiles
        Series interval;
        uint64_t interruptions{};
        double interruptionMs{};
        Series game;
        Series layer;
        Series previous;
        Series acquire;
        Series present;
        Series generation;
        uint64_t lostGenerations{};
        std::optional<nvlink::CopyTimes> copies;
        std::optional<uint64_t> sentBytes;
        std::optional<uint64_t> returnedBytes;
        std::optional<double> gameTxBytes;
        std::optional<double> generatorTxBytes;

        void add(const Sample& sample);
        /// append a later period
        void merge(const Period& other);
    };

    /// figures derived from a period
    struct Figures {
        std::optional<double> realFps;
        std::optional<double> generatedFps;
        std::optional<double> totalFps;
        std::optional<double> p95;
        std::optional<double> p99;
        std::optional<double> low; ///< 1% low of real frames
    };
    Figures figures(const Period& period);

    /// average time of a present call that is not one of the known parts
    std::optional<double> otherMs(const Period& period);
    /// average time spent on a kind of copy per real frame, all generated frames included
    std::optional<double> perFrame(const nvlink::CopyTime& time, uint64_t frames);

    /// what a period belongs to
    struct Identity {
        std::string run;
        uint64_t swapchain{};
        uint32_t width{};
        uint32_t height{};
        std::string format;
        size_t multiplier{};
        std::string transport; ///< single, nvlink or dmabuf
        std::string gamePci;
        std::string generatorPci;
    };

    /// @return one line for the log
    std::string logLine(std::string_view title, const Period& period);

    /// column names, units included
    std::string csvHeader();
    /// @param record kind of row: warmup, window, summary or after
    /// @param window number of the window, nullopt for summaries
    /// @param endUnixMs wall clock at the end of the period
    std::string csvRow(std::string_view record, const Identity& identity,
        std::optional<uint64_t> window, int64_t endUnixMs, const Period& period);

    /// appends rows to a file that several processes may share.
    /// gives up after the first failure and says so once
    class CsvFile {
    public:
        explicit CsvFile(std::string path);
        ~CsvFile();
        void append(const std::string& row);

        CsvFile(const CsvFile&) = delete;
        CsvFile& operator=(const CsvFile&) = delete;
        CsvFile(CsvFile&&) = delete;
        CsvFile& operator=(CsvFile&&) = delete;
    private:
        /// @return why the file cannot be used, empty on success
        std::string prepare();
        void fail(const std::string& reason);

        std::string path;
        int fd{-1};
    };

}
