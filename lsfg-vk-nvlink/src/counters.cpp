/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "counters.hpp"
#include "lsfg-vk-nvlink/gpu.hpp"

#include <optional>
#include <string>

#ifdef LSFGVK_HAS_NVML
#include <array>
#include <climits>

#include <dlfcn.h>
#include <nvml.h>
#endif

using namespace lsfgvk;

#ifdef LSFGVK_HAS_NVML

namespace {
    /// management library entry points
    struct Nvml {
        decltype(&nvmlInit_v2) init{};
        decltype(&nvmlDeviceGetHandleByPciBusId_v2) find{};
        decltype(&nvmlDeviceGetFieldValues) fields{};
        decltype(&nvmlDeviceGetUtilizationRates) utilization{};
        decltype(&nvmlDeviceGetPowerUsage) power{};
        decltype(&nvmlDeviceGetClockInfo) clock{};
        bool ready{};

        Nvml() {
            void* lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!lib) return;
            this->init = reinterpret_cast<decltype(this->init)>(dlsym(lib, "nvmlInit_v2"));
            this->find = reinterpret_cast<decltype(this->find)>(
                dlsym(lib, "nvmlDeviceGetHandleByPciBusId_v2"));
            this->fields = reinterpret_cast<decltype(this->fields)>(
                dlsym(lib, "nvmlDeviceGetFieldValues"));
            this->utilization = reinterpret_cast<decltype(this->utilization)>(
                dlsym(lib, "nvmlDeviceGetUtilizationRates"));
            this->power = reinterpret_cast<decltype(this->power)>(
                dlsym(lib, "nvmlDeviceGetPowerUsage"));
            this->clock = reinterpret_cast<decltype(this->clock)>(
                dlsym(lib, "nvmlDeviceGetClockInfo"));
            this->ready = this->init && this->find && this->init() == NVML_SUCCESS;
        }
    };

    const Nvml& library() {
        static const Nvml nvml{}; // stays initialized for the whole process
        return nvml;
    }
}

nvlink::GpuLoad nvlink::gpuLoad(const std::string& pci) {
    const auto& nvml = library();
    GpuLoad load{};
    nvmlDevice_t device{};
    if (!nvml.ready || nvml.find(pci.c_str(), &device) != NVML_SUCCESS)
        return load;

    nvmlUtilization_t utilization{};
    if (nvml.utilization && nvml.utilization(device, &utilization) == NVML_SUCCESS)
        load.percent = static_cast<double>(utilization.gpu);
    unsigned int value{};
    if (nvml.power && nvml.power(device, &value) == NVML_SUCCESS)
        load.watts = static_cast<double>(value) / 1000.0;
    if (nvml.clock && nvml.clock(device, NVML_CLOCK_GRAPHICS, &value) == NVML_SUCCESS)
        load.graphicsMhz = static_cast<double>(value);
    return load;
}

#else

nvlink::GpuLoad nvlink::gpuLoad(const std::string&) {
    return {};
}

#endif

#if defined(LSFGVK_HAS_NVML) && defined(NVML_FI_DEV_NVLINK_THROUGHPUT_DATA_TX)

std::optional<nvlink::Counters> nvlink::readCounters(const std::string& pci) {
    const auto& nvml = library();
    if (!nvml.ready || !nvml.fields)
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
