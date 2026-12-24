/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <optional>
#include <string>

namespace lsfgvk::nvlink {

    /// nvlink payload counters of one gpu, in KiB since driver load.
    /// global per gpu: other processes are included
    struct Counters {
        double tx{};
        double rx{};
    };

    /// read the counters of a gpu
    /// @param pci pci bus id as reported by cuda
    /// @return counters, or nullopt if they are unavailable
    std::optional<Counters> readCounters(const std::string& pci);

}
