/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "lsfg-vk-common/helpers/gpu_selector.hpp"

#include <optional>
#include <regex>
#include <string>

namespace {
    /// convert "0000:83:00.0" to "131:0.0", the form used internally
    std::optional<std::string> fromFullAddress(const std::string& selector) {
        // nvidia-smi prints eight digits for the domain, lspci -D four
        static const std::regex pattern{
            "0{4,8}:([0-9a-fA-F]{2}):([0-9a-fA-F]{2})\\.([0-7])"};
        std::smatch match{};
        if (!std::regex_match(selector, match, pattern))
            return std::nullopt;

        return std::to_string(std::stoul(match[1].str(), nullptr, 16)) + ":" +
            std::to_string(std::stoul(match[2].str(), nullptr, 16)) + "." +
            match[3].str();
    }
}

bool ls::matchesGpu(const std::string& selector, const std::string& name,
        const std::string& ids, const std::optional<std::string>& pci) {
    if (name == selector || ids == selector)
        return true;
    return pci.has_value() && *pci == fromFullAddress(selector).value_or(selector);
}
