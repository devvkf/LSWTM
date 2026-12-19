cmake_minimum_required(VERSION 3.20)
project(lswtm LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)

function(lswtm_enable_strict_warnings target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
endfunction()

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LSWTM_BUILD_TESTS "Build the unit test suite" ON)
option(LSWTM_BUILD_UI "Build the Dear ImGui Task Manager UI" ON)

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Collector library
# ---------------------------------------------------------------------------
add_library(lswtm_collectors STATIC
    src/collectors/gpu_cpu.cpp
    src/collectors/gpu_cpu.hpp
    src/collectors/host_snapshot.cpp
    src/collectors/host_snapshot.hpp
)
target_include_directories(lswtm_collectors PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/collectors
)
lswtm_enable_strict_warnings(lswtm_collectors)
target_link_libraries(lswtm_collectors PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

# proc_net.cpp is a single-translation-unit collector (processes, memory,
# disks, network, signal/renice helpers).  Compile it with PROC_NET_NO_MAIN
# so its CLI main() is left out and the library symbols are exported.
add_library(lswtm_procnet STATIC
    src/collectors/proc_net.cpp
)
target_compile_definitions(lswtm_procnet PUBLIC PROC_NET_NO_MAIN=1)
lswtm_enable_strict_warnings(lswtm_procnet)
target_include_directories(lswtm_procnet PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/collectors
)
target_link_libraries(lswtm_procnet PUBLIC Threads::Threads)

# ---------------------------------------------------------------------------
# Dear ImGui + ImPlot (FetchContent, cached under .deps/ so the build works
# offline once the dependencies have been fetched).
# ---------------------------------------------------------------------------
if(LSWTM_BUILD_UI)
    include(FetchContent)
    set(DEPS_DIR "${CMAKE_SOURCE_DIR}/.deps")
    set(IMGUI_VERSION "v1.91.5")
    set(IMPLOT_VERSION "v0.16")

    FetchContent_Declare(
        imgui
        URL https://github.com/ocornut/imgui/archive/refs/tags/${IMGUI_VERSION}.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SOURCE_DIR "${DEPS_DIR}/imgui"
    )
    FetchContent_Declare(
        implot
        URL https://github.com/epezent/implot/archive/refs/tags/${IMPLOT_VERSION}.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SOURCE_DIR "${DEPS_DIR}/implot"
    )

    # -----------------------------------------------------------------------
    # SDL2 (discovered before the ImGui target: its SDL2 backend needs SDL.h)
    # -----------------------------------------------------------------------
    find_package(SDL2 QUIET)
    if(NOT SDL2_FOUND)
        find_path(SDL2_INCLUDE_DIR SDL.h
            HINTS ENV SDL2_DIR
            PATHS /home/linuxbrew/.linuxbrew/include/SDL2
                  /usr/local/include/SDL2
                  /usr/include/SDL2)
        find_library(SDL2_LIBRARY NAMES SDL2 SDL2-2.0
            HINTS /home/linuxbrew/.linuxbrew/lib /usr/local/lib /usr/lib/x86_64-linux-gnu)
        if(SDL2_INCLUDE_DIR AND SDL2_LIBRARY)
            set(SDL2_FOUND TRUE)
            set(SDL2_INCLUDE_DIRS ${SDL2_INCLUDE_DIR})
            set(SDL2_LIBRARIES ${SDL2_LIBRARY})
        endif()
    endif()
    if(NOT SDL2_FOUND)
        message(FATAL_ERROR
            "SDL2 not found. Install libsdl2-dev (apt) or SDL2 (brew), or pass -DSDL2_DIR=...")
    endif()

    FetchContent_MakeAvailable(imgui implot)

    add_library(imgui_core STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl2.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
    )
    target_include_directories(imgui_core PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
        ${SDL2_INCLUDE_DIRS}
    )
    # ImGui's bundled gl3w-style loader (imgui_impl_opengl3_loader.h) is used,
    # so no system GL development headers are required to build.

    add_library(implot STATIC
        ${implot_SOURCE_DIR}/implot.cpp
        ${implot_SOURCE_DIR}/implot_items.cpp
    )
    target_include_directories(implot PUBLIC ${implot_SOURCE_DIR})
    target_link_libraries(implot PUBLIC imgui_core)

    # OpenGL: link the versioned runtime library directly when the dev symlink
    # (libGL.so) is absent, which is common without mesa-dev installed.
    find_library(GL_LIBRARY NAMES GL)
    if(NOT GL_LIBRARY)
        find_file(GL_LIBRARY_SO NAMES libGL.so.1
            PATHS /usr/lib/x86_64-linux-gnu /usr/lib64 /usr/lib)
        if(GL_LIBRARY_SO)
            set(GL_LIBRARY ${GL_LIBRARY_SO})
        else()
            message(FATAL_ERROR "OpenGL runtime library (libGL.so.1) not found")
        endif()
    endif()

    # -----------------------------------------------------------------------
    # Application
    # -----------------------------------------------------------------------
    add_executable(lswtm main_ui.cpp)
    target_link_libraries(lswtm PRIVATE
        imgui_core implot lswtm_collectors lswtm_procnet
        ${SDL2_LIBRARIES} ${GL_LIBRARY} Threads::Threads dl
    )
    lswtm_enable_strict_warnings(lswtm)

    install(TARGETS lswtm RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES data/lswtm.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(LSWTM_BUILD_TESTS)
    include(FetchContent)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    fetchcontent_declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    fetchcontent_makeavailable(googletest)

    enable_testing()

    # Fake libnvidia-ml.so.1 so the dlopen/NVML path is tested without an
    # NVIDIA driver present.
    add_library(nvml_stub SHARED tests/nvml_stub.c)
    set_target_properties(nvml_stub PROPERTIES PREFIX "lib" OUTPUT_NAME "nvidia-ml-stub")
    lswtm_enable_strict_warnings(nvml_stub)

    add_executable(lswtm_collector_tests
        tests/test_gpu_cpu.cpp
    )
    target_link_libraries(lswtm_collector_tests PRIVATE lswtm_collectors GTest::gtest_main)
    lswtm_enable_strict_warnings(lswtm_collector_tests)
    target_compile_definitions(lswtm_collector_tests PRIVATE
        LSWTM_NVML_STUB_PATH="$<TARGET_FILE:nvml_stub>")
    add_dependencies(lswtm_collector_tests nvml_stub)
    add_test(NAME lswtm_collector_tests COMMAND lswtm_collector_tests)
endif()
