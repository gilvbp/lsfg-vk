/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "lsfg-vk-common/helpers/errors.hpp"

#include <string>

#include <cuda.h>
#include <dlfcn.h>

// cuda.h renames functions to their versioned symbols through macros, so every
// name below expands to the symbol that matches the header used for building
#define LSFGVK_CUDA_FUNCS(X) \
    X(cuInit) X(cuGetErrorName) \
    X(cuDeviceGetCount) X(cuDeviceGet) X(cuDeviceGetUuid) X(cuDeviceGetPCIBusId) \
    X(cuDeviceCanAccessPeer) X(cuCtxEnablePeerAccess) \
    X(cuDevicePrimaryCtxRetain) X(cuCtxPushCurrent) X(cuCtxPopCurrent) \
    X(cuStreamCreate) X(cuStreamDestroy) X(cuStreamQuery) X(cuStreamSynchronize) \
    X(cuStreamWaitEvent) X(cuEventCreate) X(cuEventDestroy) X(cuEventRecord) \
    X(cuMemAlloc) X(cuMemFree) X(cuMemsetD8Async) X(cuMemcpy3DPeerAsync) X(cuMemcpy2DAsync) \
    X(cuImportExternalMemory) X(cuDestroyExternalMemory) \
    X(cuExternalMemoryGetMappedMipmappedArray) \
    X(cuMipmappedArrayGetLevel) X(cuMipmappedArrayDestroy) \
    X(cuImportExternalSemaphore) X(cuDestroyExternalSemaphore) \
    X(cuWaitExternalSemaphoresAsync) X(cuSignalExternalSemaphoresAsync)

// only used for statistics, may be missing
#define LSFGVK_CUDA_OPTIONAL_FUNCS(X) \
    X(cuEventQuery) X(cuEventElapsedTime)

#define LSFGVK_STR_(x) #x
#define LSFGVK_STR(x) LSFGVK_STR_(x)

namespace lsfgvk::nvlink {

    /// cuda driver api, opened at runtime
    struct Cuda {
#define X(name) decltype(&::name) name{};
        LSFGVK_CUDA_FUNCS(X)
        LSFGVK_CUDA_OPTIONAL_FUNCS(X)
#undef X

        /// @throws ls::error if the driver library is missing or too old
        Cuda() {
            void* lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!lib)
                throw ls::error("libcuda.so.1 is not available");
#define X(name) \
            this->name = reinterpret_cast<decltype(this->name)>(dlsym(lib, LSFGVK_STR(name))); \
            if (!this->name) \
                throw ls::error("libcuda.so.1 lacks " LSFGVK_STR(name));
            LSFGVK_CUDA_FUNCS(X)
#undef X
#define X(name) \
            this->name = reinterpret_cast<decltype(this->name)>(dlsym(lib, LSFGVK_STR(name)));
            LSFGVK_CUDA_OPTIONAL_FUNCS(X)
#undef X
            this->check(this->cuInit(0), "cuInit()");
        }

        /// turn cuda errors into exceptions
        void check(CUresult res, const char* what) const {
            if (res == CUDA_SUCCESS) return;
            const char* name{};
            this->cuGetErrorName(res, &name);
            throw ls::error(std::string(what) + " failed: " + (name ? name : "unknown")
                + " (" + std::to_string(static_cast<int>(res)) + ")");
        }
    };

    /// get the driver api, a failed attempt is retried on the next call
    inline const Cuda& cuda() {
        static const Cuda instance{};
        return instance;
    }

    /// makes a cuda context current for the lifetime of the object
    class Current {
    public:
        explicit Current(CUcontext ctx) {
            cuda().check(cuda().cuCtxPushCurrent(ctx), "cuCtxPushCurrent()");
        }
        ~Current() {
            CUcontext old{};
            cuda().cuCtxPopCurrent(&old);
        }
        Current(const Current&) = delete;
        Current& operator=(const Current&) = delete;
        Current(Current&&) = delete;
        Current& operator=(Current&&) = delete;
    };

    /// owns a cuda handle and the function that destroys it
    template<typename T>
    class Handle {
    public:
        Handle() = default;
        /// prepare the handle for a creation function
        /// @param ctx context the handle belongs to
        /// @param destroy function that destroys it
        T* put(CUcontext ctx, CUresult (*destroy)(T)) {
            this->ctx = ctx;
            this->destroy = destroy;
            return &this->value;
        }
        operator T() const { return this->value; } // NOLINT (implicit by design)

        ~Handle() {
            if (!this->value || cuda().cuCtxPushCurrent(this->ctx) != CUDA_SUCCESS)
                return;
            this->destroy(this->value);
            CUcontext old{};
            cuda().cuCtxPopCurrent(&old);
        }
        Handle(const Handle&) = delete;
        Handle& operator=(const Handle&) = delete;
        Handle(Handle&&) = delete;
        Handle& operator=(Handle&&) = delete;
    private:
        T value{};
        CUcontext ctx{};
        CUresult (*destroy)(T){};
    };

}
