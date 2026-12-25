/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <optional>
#include <string>

namespace lsfgvk::nvlink {

    /// load of a gpu, all processes included. figures the driver does not report are empty
    struct GpuLoad {
        std::optional<double> percent;     ///< time with work on the gpu
        std::optional<double> watts;
        std::optional<double> graphicsMhz;
    };

    /// ask the management library for the load of a gpu. may take milliseconds,
    /// so keep it away from threads that present
    /// @param pci address in the notation of lspci -D
    /// @return empty figures without an nvidia gpu or without the library
    GpuLoad gpuLoad(const std::string& pci);

}
