set(LAYER_SOURCES
    "src/entrypoint.cpp"
    "src/hud.cpp"
    "src/instance.cpp"
    "src/overlay.cpp"
    "src/stats.cpp"
    "src/swapchain.cpp"
    "src/telemetry.cpp")

add_library(lsfg-vk-layer SHARED ${LAYER_SOURCES})

target_link_libraries(lsfg-vk-layer
    PUBLIC lsfg-vk-common
    PUBLIC lsfg-vk-backend
    PUBLIC lsfg-vk-nvlink)

target_compile_options(lsfg-vk-layer PRIVATE
    -Wno-unknown-warning-option
    -Wno-unsafe-buffer-usage) # Array indexing

set_target_properties(lsfg-vk-layer PROPERTIES
    CXX_VISIBILITY_PRESET hidden)

configure_file(
    "VkLayer_LSFGVK_frame_generation.json.in"
    "VkLayer_LSFGVK_frame_generation.json"
    @ONLY)

install(TARGETS lsfg-vk-layer
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/VkLayer_LSFGVK_frame_generation.json"
    DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/vulkan/implicit_layer.d")

if(LSFGVK_BUILD_TESTS)
    add_executable(lsfg-vk-stats-test "tests/stats.cpp" "src/stats.cpp")
    target_include_directories(lsfg-vk-stats-test PRIVATE src)
    target_link_libraries(lsfg-vk-stats-test PRIVATE lsfg-vk-nvlink)
    add_test(NAME stats COMMAND lsfg-vk-stats-test)

    add_executable(lsfg-vk-hud-test "tests/hud.cpp" "src/hud.cpp" "src/stats.cpp")
    target_include_directories(lsfg-vk-hud-test PRIVATE src)
    target_link_libraries(lsfg-vk-hud-test PRIVATE lsfg-vk-nvlink)
    add_test(NAME hud COMMAND lsfg-vk-hud-test)
endif()
