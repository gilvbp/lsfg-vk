/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace lsfgvk::nvlink {

    /// time spent on one kind of copy, measured on the gpu that ran it
    struct CopyTime {
        double totalMs{};
        double worstMs{};
        uint64_t count{};

        void add(double ms) {
            this->totalMs += ms;
            this->worstMs = std::max(this->worstMs, ms);
            ++this->count;
        }
        void merge(const CopyTime& other) {
            this->totalMs += other.totalMs;
            this->worstMs = std::max(this->worstMs, other.worstMs);
            this->count += other.count;
        }
    };

    /// copies of a bridge, measured with cuda events
    struct CopyTimes {
        uint64_t frames{}; ///< real frames measured
        uint64_t lost{};   ///< real frames that could not be measured
        CopyTime send;          ///< captured frame to the generating gpu
        CopyTime sendLanding;   ///< staging memory to image on the generating gpu
        CopyTime giveBack;        ///< generated frame to the gpu of the game
        CopyTime giveBackLanding; ///< staging memory to image on the gpu of the game

        void merge(const CopyTimes& other) {
            this->frames += other.frames;
            this->lost += other.lost;
            this->send.merge(other.send);
            this->sendLanding.merge(other.sendLanding);
            this->giveBack.merge(other.giveBack);
            this->giveBackLanding.merge(other.giveBackLanding);
        }
    };

    /// amount of data moved since a bridge was created
    struct Traffic {
        uint64_t sentBytes{};     ///< pixels sent to the generating gpu
        uint64_t returnedBytes{}; ///< pixels sent back
        /// nvlink data sent by each gpu since driver load, all processes included
        std::optional<double> gameTxBytes;
        std::optional<double> generatorTxBytes;
    };

}
