cmake_minimum_required(VERSION 3.22.1)

project(Orion)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2 -Wno-unused-function -Wimplicit-function-declaration")

add_subdirectory(OpenXR-SDK)
add_subdirectory(adrenotools)

# ZeroFG: the Vulkan compute frame generator (Apache-2.0 OR GPL-2.0-or-later), with Orion's changes for Vulkan 1.1 drivers
# (see zerofg/ATTRIBUTION.md and docs/framegen). Its shaders are the SPIR-V 1.3 set in zerofg/shaders/prebuilt/rc3.
add_library(zerofg STATIC
        zerofg/src/zerofg.cc
        zerofg/src/df/df_context.cc
        zerofg/src/rc7/rc7_context.cc
        zerofg/src/hud/hud_layer.cc
)
target_include_directories(zerofg PUBLIC zerofg/include PRIVATE zerofg/src zerofg/shaders/prebuilt/rc3)
target_compile_features(zerofg PUBLIC cxx_std_20)
target_compile_options(zerofg PRIVATE -O2 -fvisibility=hidden)

# Add Winlator shared library
add_library(orion SHARED
        xr/engine.c
        xr/framebuffer.c
        xr/input.c
        xr/main.c
        xr/math.c
        xr/renderer.c
        orion/cpu_map.c
        orion/drawable.c
        orion/gpu_image.c
        orion/sysvshared_memory.c
        orion/xconnector_epoll.c
        orion/xinput_stream.c
        orion/xoutput_stream.c
        orion/arrays.c
        orion/perfboost.c
        orion/mali_counters.cpp
        orion/kgsl_busy.cpp
        orion/accel_probe.cpp
        orion/framegen_selftest.cpp
        orion/framegen_device.cpp
        orion/renderer/frame_gen.cpp
        orion/vulkan.c
        orion/renderer/egl.cpp
        orion/pulse_tap.cpp
        orion/renderer/renderer_jni.cpp
        orion/renderer/shader.cpp
        orion/renderer/window.cpp
        orion/renderer/cursor.cpp
        orion/renderer/xform.cpp
        orion/renderer/view_transformation.cpp
)

target_compile_options(orion PRIVATE -Wall -Wextra)
target_include_directories(orion PRIVATE orion/renderer orion/include zerofg/shaders/prebuilt/rc3)

target_link_libraries(orion
        log
        android
        jnigraphics
        openxr_loader
        aaudio
        EGL
        GLESv2
        GLESv3
        adrenotools
        vulkan
        zerofg
)

# Fake evdev devices for controller emulation (loaded via LD_PRELOAD into the guest)
add_library(fakeinput SHARED
        orion/fakeinput.cpp
)

target_compile_options(fakeinput PRIVATE -Wall -Wextra -fvisibility=hidden)

target_link_libraries(fakeinput
        log
        dl
)

# A cache for directory reads on Android shared storage (FUSE), loaded with LD_PRELOAD into the guest: a case-insensitive or missing-name lookup of Wine reads the whole directory,
# which costs tens of milliseconds a time through the storage daemon (DIRSHIM_OFF=1 turns it off)
add_library(dirshim SHARED
        orion/dirshim.c
)

target_link_libraries(dirshim
        dl
)