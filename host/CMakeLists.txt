# Copyright 2025 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.


if(CONFIG_AEMU)
    add_compile_definitions(GFXSTREAM_BUILD_WITH_SNAPSHOT_SUPPORT)
    add_compile_definitions(CONFIG_AEMU)
endif()

add_compile_definitions(VK_BASE_VERSION_1_0)
add_compile_definitions(VK_BASE_VERSION_1_1)
add_compile_definitions(VK_BASE_VERSION_1_2)
add_compile_definitions(VK_BASE_VERSION_1_3)
add_compile_definitions(VK_BASE_VERSION_1_4)
add_compile_definitions(VK_COMPUTE_VERSION_1_0)
add_compile_definitions(VK_COMPUTE_VERSION_1_1)
add_compile_definitions(VK_COMPUTE_VERSION_1_2)
add_compile_definitions(VK_COMPUTE_VERSION_1_3)
add_compile_definitions(VK_COMPUTE_VERSION_1_4)
add_compile_definitions(VK_GRAPHICS_VERSION_1_0)
add_compile_definitions(VK_GRAPHICS_VERSION_1_1)
add_compile_definitions(VK_GRAPHICS_VERSION_1_2)
add_compile_definitions(VK_GRAPHICS_VERSION_1_3)
add_compile_definitions(VK_GRAPHICS_VERSION_1_4)

add_library(
        gfxstream_backend_headers
        INTERFACE)
target_include_directories(
        gfxstream_backend_headers
        INTERFACE
        include)

add_subdirectory(address_space)
add_subdirectory(common)
add_subdirectory(features)
add_subdirectory(iostream)
add_subdirectory(library)
add_subdirectory(tracing)
add_subdirectory(decoder_common)
add_subdirectory(compressed_textures)
add_subdirectory(renderdoc)
add_subdirectory(native_window)

add_library(
    gfxstream_backend.headers
    INTERFACE
    )
target_link_libraries(
    gfxstream_backend.headers
    INTERFACE
    gfxstream_features.headers
    gfxstream_host_decoder_common
    gfxstream_host_renderdoc
    )
target_include_directories(
    gfxstream_backend.headers
    INTERFACE
    include
    )


add_subdirectory(gl)
add_subdirectory(renderControl_dec)
add_subdirectory(vulkan)

# Stream server core
set(stream-server-core-sources
    buffer.cpp
    channel_stream.cpp
    color_buffer.cpp
    frame_buffer.cpp
    read_buffer.cpp
    render_channel_impl.cpp
    render_control.cpp
    renderer_impl.cpp
    render_lib_impl.cpp
    render_thread.cpp
    render_thread_info.cpp
    render_window.cpp
    ring_stream.cpp
    sync_thread.cpp
    virtio_gpu_context.cpp
    virtio_gpu_frontend.cpp
    virtio_gpu_pipe.cpp
    virtio_gpu_resource.cpp
    virtio_gpu_ring_blob.cpp
    virtio_gpu_timelines.cpp
    vsync_thread.cpp)





# Compile everything as a static library first so that unit tests can call non-exported functions
add_library(
        gfxstream_backend_static
        STATIC
        ${stream-server-core-sources}
)
target_link_libraries(
        gfxstream_backend_static
        PUBLIC
        ${GFXSTREAM_HOST_COMMON_LIB}
        gfxstream_backend.headers
        gfxstream_common_base
        gfxstream_common_build_info
        gfxstream_common_logging
        gfxstream_drm_headers
        gfxstream_features
        gfxstream_glm_headers
        gfxstream_host_address_space
        gfxstream_host_common
        gfxstream_host_decoder_common
        gfxstream_host_iostream
        gfxstream_host_library
        gfxstream_host_renderdoc
        gfxstream_host_tracing
        gfxstream_opengl_headers
        gfxstream_openglesdispatch
        gfxstream-gl-server
        gfxstream-vulkan-server
        GLES_CM_translator_static
        renderControl_dec
        gfxstream_host_native_window
        )
if(NOT APPLE AND NOT WIN32)
    target_link_libraries(gfxstream_backend_static PUBLIC gfxstream_xcb_headers)
endif()

target_include_directories(
        gfxstream_backend_static
        PUBLIC
        ${GFXSTREAM_REPO_ROOT}
        ${GFXSTREAM_REPO_ROOT}/host
        ${GFXSTREAM_REPO_ROOT}/host/include
        ${GFXSTREAM_REPO_ROOT}/host/gfxstream_host_decoder_common
        ${GFXSTREAM_REPO_ROOT}/host/gl
        ${GFXSTREAM_REPO_ROOT}/host/gl/glestranslator/include
        ${GFXSTREAM_REPO_ROOT}/host/vulkan
        ${GFXSTREAM_REPO_ROOT}/host/vulkan/cereal/common
        )

if (APPLE)
    target_link_libraries(gfxstream_backend_static PUBLIC "-framework AppKit -framework QuartzCore -framework IOSurface")
endif()
if (WIN32)
    target_link_libraries(gfxstream_backend_static PRIVATE D3d9.lib)
endif()

# Suppress some warnings
target_compile_options(
    gfxstream_backend_static
    PRIVATE
    -Wall
    -Wextra
    # TODO: renable
    # -Werror
    -Wno-missing-field-initializers
    -Wno-unused-parameter
    -Wno-unused-private-field
    -Wno-return-type-c-linkage
    -Wno-extern-c-compat
    -DGFXSTREAM_ENABLE_HOST_GLES=1
    )

# gfxstream_backend.dll
add_library(
    gfxstream_backend
    SHARED
    render_api.cpp
    virtio_gpu_gfxstream_renderer.cpp)

target_link_libraries(
    gfxstream_backend
    PUBLIC
    gfxstream_common_build_info
    gfxstream_common_utils
    gfxstream_features
    gfxstream_host_common
    gfxstream_host_tracing
    gfxstream_backend_static
    PRIVATE
    )

if (APPLE)
    set_target_properties(gfxstream_backend
        PROPERTIES
        LINK_FLAGS  "-undefined dynamic_lookup -flat_namespace")
endif()

if (LINUX)
    # Make sure we embed an build-id that can be used by crashpad.
    target_link_options(gfxstream_backend PRIVATE "LINKER:--build-id=sha1")
endif()

# https://gcc.gnu.org/bugzilla/show_bug.cgi?id=90050
if(CMAKE_CXX_COMPILER_ID MATCHES GNU)
    target_link_libraries(
        gfxstream_backend
        PUBLIC
        -lstdc++fs)
endif()

if(CONFIG_AEMU)
    android_install_shared_library(TARGET gfxstream_backend)
else()
    install(
      TARGETS gfxstream_backend RUNTIME DESTINATION ${CMAKE_INSTALL_PREFIX} LIBRARY DESTINATION ${CMAKE_INSTALL_PREFIX})
endif()

# Testing libraries
add_subdirectory(testlibs)

if (ENABLE_VKCEREAL_TESTS)

set(LIST_OF_TESTS)
function(discover_tests test_name)
if (WIN32)
    gtest_discover_tests(
        ${test_name}
        ${ARGN})
    list(APPEND LIST_OF_TESTS ${test_name})
    set(LIST_OF_TESTS ${LIST_OF_TESTS} PARENT_SCOPE)
else()
    gtest_discover_tests(
        ${test_name}
        ${ARGN}
    )
endif()
endfunction()
    # Backend unit tests
    add_executable(
        gfxstream_backend_unittests
        gfxstream_unittest.cpp
        features/features_unittest.cpp)
    target_link_libraries(
        gfxstream_backend_unittests
        PRIVATE
        gfxstream_backend
        gfxstream_common_testenv
        gfxstream_host_testing_oswindow_support
        ${GFXSTREAM_BASE_LIB}
        gtest_main)
    discover_tests(gfxstream_backend_unittests)

    # Basic opengl rendering tests##################################################
    add_executable(
        OpenglRender_unittests
        frame_buffer_unittest.cpp
        ring_stream_unittest.cpp
        vsync_thread_unittest.cpp
        tests/GLES1Dispatch_unittest.cpp
        tests/DefaultFramebufferBlit_unittest.cpp
        tests/TextureDraw_unittest.cpp
        tests/StalePtrRegistry_unittest.cpp
        )
    target_link_libraries(
        OpenglRender_unittests
        PRIVATE
        gfxstream_backend_static
        gfxstream_common_base
        gfxstream_common_testenv
        gfxstream_host_common
        gfxstream_host_testing_support
        gmock
        gtest_main)
    if (LINUX)
        target_compile_definitions(
            OpenglRender_unittests
            PRIVATE GFXSTREAM_HAS_X11=1)
        target_link_libraries(
            OpenglRender_unittests
            PRIVATE x11_testing_support)
    endif()
    discover_tests(OpenglRender_unittests)

    # Snapshot tests################################################################
    add_executable(
        OpenglRender_snapshot_unittests
        tests/GLSnapshotBuffers_unittest.cpp
        tests/GLSnapshotFramebufferControl_unittest.cpp
        tests/GLSnapshotFramebuffers_unittest.cpp
        tests/GLSnapshotMultisampling_unittest.cpp
        tests/GLSnapshotPixelOperations_unittest.cpp
        tests/GLSnapshotPixels_unittest.cpp
        tests/GLSnapshotPrograms_unittest.cpp
        tests/GLSnapshotRasterization_unittest.cpp
        tests/GLSnapshotRenderbuffers_unittest.cpp
        tests/GLSnapshotRendering_unittest.cpp
        tests/GLSnapshotShaders_unittest.cpp
        tests/GLSnapshotTextures_unittest.cpp
        tests/GLSnapshotTransformation_unittest.cpp
        tests/GLSnapshotVertexAttributes_unittest.cpp
        tests/GLSnapshot_unittest.cpp)
    target_link_libraries(
        OpenglRender_snapshot_unittests
        PRIVATE
        gfxstream_host_testing_support
        gfxstream_backend_static
        gfxstream_common_base
        gfxstream_host_common
        gtest_main)
    discover_tests(OpenglRender_snapshot_unittests)

    # Vulkan tests##################################################################
    add_executable(
        Vulkan_unittests
        virtio_gpu_timelines_tests.cpp
        vulkan/compositor_vk_unittest.cpp
        vulkan/dependency_graph_tests.cpp
        vulkan/device_op_tracker_unittest.cpp
        vulkan/display_vk_unittest.cpp
        vulkan/swap_chain_state_vk_unittest.cpp
        vulkan/vk_common_operations_tests.cpp
        vulkan/vk_decoder_global_state_unittest.cpp
        vulkan/vk_decoder_internal_structs_tests.cpp
        vulkan/vk_decoder_snapshot_tests.cpp
        vulkan/vk_decoder_snapshot_utils_unittests.cpp
        vulkan/vk_emulated_physical_device_memory_tests.cpp
        vulkan/vk_emulated_physical_device_queue_tests.cpp
        vulkan/vk_format_utils_unittest.cpp
        vulkan/vk_memory_allocation_helper_tests.cpp
        vulkan/vk_qsri_timeline_unittest.cpp
        vulkan/vk_utils_tests.cpp
        vulkan/vulkan_unittest.cpp
    )
    target_link_libraries(
        Vulkan_unittests
        PRIVATE
        gfxstream_backend_static
        gfxstream_common_base
        gfxstream_common_testenv
        gfxstream_host_testing_oswindow_support
        gfxstream_host_testing_support
        gfxstream-vulkan-server
        gtest
        gtest_main
        gmock)
    if (APPLE)
        target_compile_definitions(
            Vulkan_unittests
            PRIVATE
            -DVK_USE_PLATFORM_METAL_EXT)
        target_link_libraries(
            Vulkan_unittests
            PUBLIC
            "-framework AppKit"
            "-framework OpenGL")
    elseif (QNX)
        target_compile_definitions(Vulkan_unittests PRIVATE -DVK_USE_PLATFORM_SCREEN_QNX)
    elseif (UNIX)
        target_compile_definitions(Vulkan_unittests PRIVATE -DVK_USE_PLATFORM_XCB_KHR)
    endif()
    discover_tests(
            Vulkan_unittests
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

    if (CONFIG_AEMU)
        # Temporary studio-only internal-state tests for VkDecoderGlobalState::Impl.
        # Built as a separate executable so including vk_decoder_global_state.cpp
        # does not collide with vk_decoder_global_state_unittest.cpp or
        # gfxstream-vulkan-server symbols.
        add_executable(
            VkDecoderGlobalStateInternal_unittests
            vulkan/vk_decoder_global_state_internal_unittest.cpp
        )
        target_link_libraries(
            VkDecoderGlobalStateInternal_unittests
            PRIVATE
            gfxstream_backend_static
            gfxstream_common_base
            gfxstream_common_testenv
            gfxstream_host_testing_oswindow_support
            gfxstream_host_testing_support
            gfxstream-vulkan-server
            gtest
            gtest_main
            gmock)
        if (APPLE)
            target_compile_definitions(
                VkDecoderGlobalStateInternal_unittests
                PRIVATE
                -DVK_USE_PLATFORM_METAL_EXT)
            target_link_libraries(
                VkDecoderGlobalStateInternal_unittests
                PUBLIC
                "-framework AppKit"
                "-framework OpenGL")
        elseif (QNX)
            target_compile_definitions(
                VkDecoderGlobalStateInternal_unittests PRIVATE -DVK_USE_PLATFORM_SCREEN_QNX)
        elseif (UNIX)
            target_compile_definitions(
                VkDecoderGlobalStateInternal_unittests PRIVATE -DVK_USE_PLATFORM_XCB_KHR)
        endif()
        discover_tests(
                VkDecoderGlobalStateInternal_unittests
                WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
    endif()


    file(GLOB Vulkan_unittests_datafiles "vulkan/testdata/*.png")
    add_custom_command(TARGET Vulkan_unittests POST_BUILD
                       COMMAND ${CMAKE_COMMAND} -E make_directory
                            ${CMAKE_BINARY_DIR}/testdata
                       COMMAND ${CMAKE_COMMAND} -E copy_if_different
                            ${Vulkan_unittests_datafiles}
                            ${CMAKE_BINARY_DIR}/testdata)

    add_executable(
            Vulkan_integrationtests
            vulkan/emulated_textures/testing/ComputePipelineRestoration_integrationtest.cpp
            vulkan/testing/VkDecoderTestDispatch.h
            vulkan/testing/VulkanTestHelper.cpp
    )
    target_link_libraries(
            Vulkan_integrationtests
            PRIVATE
            gfxstream_backend_static
            gfxstream_common_base
            gfxstream_common_testenv
            gfxstream-gl-server
            gfxstream-vulkan-server
            gfxstream_host_testing_support
            gtest
            gtest_main
            gmock)
    discover_tests(Vulkan_integrationtests)
endif()
if (WIN32)
    set(BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    configure_file(../toolchain/cmake/SetWin32TestEnvironment.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/SetWin32TestEnvironment.cmake @ONLY)
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES ${CMAKE_CURRENT_BINARY_DIR}/SetWin32TestEnvironment.cmake)
endif()
