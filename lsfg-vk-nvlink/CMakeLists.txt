# headers only: libcuda and libnvidia-ml are opened at runtime, so the layer
# keeps loading on systems (and containers) that do not have them
find_path(LSFGVK_CUDA_INCLUDE_DIR cuda.h
    HINTS /opt/cuda/include /opt/cuda/targets/x86_64-linux/include /usr/local/cuda/include)
find_path(LSFGVK_NVML_INCLUDE_DIR nvml.h
    HINTS /opt/cuda/include /opt/cuda/targets/x86_64-linux/include /usr/local/cuda/include)

add_library(lsfg-vk-nvlink STATIC
    "src/bridge.cpp"
    "src/counters.cpp")

target_include_directories(lsfg-vk-nvlink
    PUBLIC include)

target_link_libraries(lsfg-vk-nvlink
    PUBLIC lsfg-vk-common
    PRIVATE ${CMAKE_DL_LIBS})

if(LSFGVK_NVLINK AND LSFGVK_CUDA_INCLUDE_DIR)
    message(STATUS "NVLink transport enabled (${LSFGVK_CUDA_INCLUDE_DIR})")
    target_compile_definitions(lsfg-vk-nvlink PRIVATE LSFGVK_HAS_CUDA)
    target_include_directories(lsfg-vk-nvlink SYSTEM PRIVATE ${LSFGVK_CUDA_INCLUDE_DIR})
    if(LSFGVK_NVML_INCLUDE_DIR)
        target_compile_definitions(lsfg-vk-nvlink PRIVATE LSFGVK_HAS_NVML)
        target_include_directories(lsfg-vk-nvlink SYSTEM PRIVATE ${LSFGVK_NVML_INCLUDE_DIR})
    else()
        message(STATUS "nvml.h not found, the NVLink route cannot be verified at runtime")
    endif()
else()
    message(STATUS "NVLink transport disabled")
endif()

target_compile_options(lsfg-vk-nvlink PRIVATE
    -Wno-unknown-warning-option
    -Wno-unsafe-buffer-usage)

set_target_properties(lsfg-vk-nvlink PROPERTIES
    CXX_VISIBILITY_PRESET hidden)
