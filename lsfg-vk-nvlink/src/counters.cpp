/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "counters.hpp"

#include <optional>
#include <string>

#ifdef LSFGVK_HAS_NVML
#include <array>
#include <climits>

#include <dlfcn.h>
#include <nvml.h>
#endif

using namespace lsfgvk;

#if defined(LSFGVK_HAS_NVML) && defined(NVML_FI_DEV_NVLINK_THROUGHPUT_DATA_TX)

namespace {
    /// management library entry points
    struct Nvml {
        decltype(&nvmlInit_v2) init{};
        decltype(&nvmlDeviceGetHandleByPciBusId_v2) find{};
        decltype(&nvmlDeviceGetFieldValues) fields{};
        bool ready{};

        Nvml() {
            void* lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!lib) return;
            this->init = reinterpret_cast<decltype(this->init)>(dlsym(lib, "nvmlInit_v2"));
            this->find = reinterpret_cast<decltype(this->find)>(
                dlsym(lib, "nvmlDeviceGetHandleByPciBusId_v2"));
            this->fields = reinterpret_cast<decltype(this->fields)>(
                dlsym(lib, "nvmlDeviceGetFieldValues"));
            this->ready = this->init && this->find && this->fields
                && this->init() == NVML_SUCCESS;
        }
    };
}

std::optional<nvlink::Counters> nvlink::readCounters(const std::string& pci) {
    static const Nvml nvml{}; // stays initialized for the whole process
    if (!nvml.ready)
        return std::nullopt;

    nvmlDevice_t device{};
    if (nvml.find(pci.c_str(), &device) != NVML_SUCCESS)
        return std::nullopt;

    std::array<nvmlFieldValue_t, 2> values{};
    values[0].fieldId = NVML_FI_DEV_NVLINK_THROUGHPUT_DATA_TX;
    values[1].fieldId = NVML_FI_DEV_NVLINK_THROUGHPUT_DATA_RX;
    values[0].scopeId = values[1].scopeId = UINT_MAX; // sum of all links
    if (nvml.fields(device, 2, values.data()) != NVML_SUCCESS)
        return std::nullopt;
    for (const auto& value : values)
        if (value.nvmlReturn != NVML_SUCCESS
                || value.valueType != NVML_VALUE_TYPE_UNSIGNED_LONG_LONG)
            return std::nullopt;

    return Counters{
        .tx = static_cast<double>(values[0].value.ullVal),
        .rx = static_cast<double>(values[1].value.ullVal)
    };
}

#else

std::optional<nvlink::Counters> nvlink::readCounters(const std::string&) {
    return std::nullopt;
}

#endif
