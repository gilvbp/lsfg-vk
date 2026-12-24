/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <optional>
#include <string>

namespace ls {

    /// check whether a gpu matches a configured selector
    /// @param selector device name, "0xVVVV:0xDDDD", decimal "bus:device.function"
    ///                 or the hexadecimal "domain:bus:device.function" form printed
    ///                 by lspci -D and nvidia-smi (e.g. "0000:83:00.0")
    /// @param name device name
    /// @param ids vendor and device id formatted as "0xVVVV:0xDDDD"
    /// @param pci pci address formatted as decimal "bus:device.function"
    /// @return true if the gpu matches
    bool matchesGpu(const std::string& selector, const std::string& name,
        const std::string& ids, const std::optional<std::string>& pci);

}
