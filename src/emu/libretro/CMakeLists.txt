# EKA2L1 as a libretro core.
#
# Configure the whole tree with -DEKA2L1_BUILD_LIBRETRO=ON. The core is written to
# ${CMAKE_BINARY_DIR}/libretro/, together with the "system/eka2l1" folder it needs at runtime.

add_library(eka2l1_libretro SHARED
    include/libretro.h
    include/libretro_frontend/audio_libretro.h
    include/libretro_frontend/context_libretro.h
    src/audio_libretro.cpp
    src/core.cpp)

target_include_directories(eka2l1_libretro PRIVATE include)

target_link_libraries(eka2l1_libretro PRIVATE
    common
    config
    cpu
    drivers
    epoc
    epockern
    epocpkg
    epocservs
    epocutils
    glad
    glm
    sqlite3
    yaml-cpp)

if (ENABLE_SCRIPTING)
    # The built-in game patches register themselves from static initialisers.
    if (APPLE)
        target_link_libraries(eka2l1_libretro PRIVATE -Wl,-force_load,$<TARGET_FILE:scripting>)
    elseif (MSVC)
        target_link_libraries(eka2l1_libretro PRIVATE scripting)
        target_link_options(eka2l1_libretro PRIVATE "/WHOLEARCHIVE:scripting")
    else()
        target_link_libraries(eka2l1_libretro PRIVATE -Wl,--whole-archive $<TARGET_FILE:scripting> -Wl,--no-whole-archive)
    endif()
    add_dependencies(eka2l1_libretro scripting)
endif()

# Guest-side DLL replacements built (or copied prebuilt) by src/patch.
add_dependencies(eka2l1_libretro
    audiooutputrouting
    avkonfep
    ecam
    scdv
    mediaclientaudio
    mediaclientaudiostream
    mediaclientvideo
    vibractrl
    backlightctrl
    postingsurfacefactory
    goommonitor
    ssl
    commdb)

if (ANDROID)
    target_link_libraries(eka2l1_libretro PRIVATE android log EGL)
    set(EKA2L1_LIBRETRO_SUFFIX "_android")

    if (${CMAKE_ANDROID_ARCH_ABI} MATCHES "arm64-v8a")
        target_link_options(eka2l1_libretro PRIVATE "-Wl,-Bsymbolic")
    endif()
else()
    set(EKA2L1_LIBRETRO_SUFFIX "")
endif()

if (UNIX AND NOT APPLE)
    # Keep our copies of bundled libraries (fmt, spdlog, yaml...) from clashing with other cores.
    target_link_options(eka2l1_libretro PRIVATE "-Wl,--exclude-libs,ALL" "-Wl,-Bsymbolic")
endif()

set(EKA2L1_LIBRETRO_OUT "${CMAKE_BINARY_DIR}/libretro")

set_target_properties(eka2l1_libretro PROPERTIES
    PREFIX ""
    OUTPUT_NAME "eka2l1_libretro${EKA2L1_LIBRETRO_SUFFIX}"
    LIBRARY_OUTPUT_DIRECTORY "${EKA2L1_LIBRETRO_OUT}"
    RUNTIME_OUTPUT_DIRECTORY "${EKA2L1_LIBRETRO_OUT}")

# The runtime files go to RetroArch's system/eka2l1 folder.
if (ANDROID OR EKA2L1_IOS)
    set(EKA2L1_LIBRETRO_SHADERS "${PROJECT_SOURCE_DIR}/src/emu/drivers/resources/gles/")
else()
    set(EKA2L1_LIBRETRO_SHADERS "${PROJECT_SOURCE_DIR}/src/emu/drivers/resources/gl/")
endif()

set(EKA2L1_LIBRETRO_SYSTEM "${EKA2L1_LIBRETRO_OUT}/system/eka2l1")

add_custom_command(
    TARGET eka2l1_libretro
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_LIBRETRO_SYSTEM}/resources/upscale"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_LIBRETRO_SYSTEM}/compat"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_LIBRETRO_SYSTEM}/patch"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_LIBRETRO_SYSTEM}/scripts"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_LIBRETRO_SYSTEM}/firmware"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EKA2L1_LIBRETRO_SYSTEM}/licenses"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${EKA2L1_LIBRETRO_SHADERS}" "${EKA2L1_LIBRETRO_SYSTEM}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/src/emu/drivers/resources/upscale/" "${EKA2L1_LIBRETRO_SYSTEM}/resources/upscale/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PROJECT_SOURCE_DIR}/src/emu/drivers/resources/defaultbank.hsb" "${EKA2L1_LIBRETRO_SYSTEM}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PROJECT_SOURCE_DIR}/src/emu/drivers/resources/defaultbank.sf2" "${EKA2L1_LIBRETRO_SYSTEM}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/miscs/compat/" "${EKA2L1_LIBRETRO_SYSTEM}/compat/"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/src/scripts/" "${EKA2L1_LIBRETRO_SYSTEM}/scripts/"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_BINARY_DIR}/bin/patch/" "${EKA2L1_LIBRETRO_SYSTEM}/patch/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/eka2l1_libretro.info" "${EKA2L1_LIBRETRO_OUT}/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/README.md" "${EKA2L1_LIBRETRO_OUT}/")
