/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <optional>
#include <string>

namespace lsfgvk::cli::nvlink {

    /// options for the "nvlink" command
    struct Options {
        std::optional<std::string> dll;
        bool allow_fp16{false};
        int width{1920};
        int height{1080};

        float flow{1.0F};
        int multiplier{2};
        bool performance_mode{false};
        bool hdr{false};
        std::string render_gpu;
        std::string gpu;

        int frames{6};
        int duration{5};
    };

    /// run the "nvlink" command
    /// @param opts the command options
    int run(const Options& opts);

}
