cmake_minimum_required(VERSION 3.22)
project(lgpe_android LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${LGPE_NATIVE_OUTPUT}/${ANDROID_ABI}")
set(upstream "${CMAKE_CURRENT_LIST_DIR}/../letsgo-recomp-main")
set(rt "${upstream}/runtime")
set(imgui "${upstream}/third_party/imgui")
set(smaa "${upstream}/third_party/smaa")

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
add_subdirectory("${LGPE_SDL}" sdl EXCLUDE_FROM_ALL)

add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/smaa_hlsl.inc"
    COMMAND "${LGPE_PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/smaa_include.py"
            "${smaa}/SMAA.hlsl" "${CMAKE_CURRENT_BINARY_DIR}/smaa_hlsl.inc"
    DEPENDS "${smaa}/SMAA.hlsl" "${CMAKE_CURRENT_LIST_DIR}/../tools/smaa_include.py"
    VERBATIM)

# GPU drivers (runtime/nvn/vulkan/gpu_driver.c): Vulkan is called through volk's function pointers, loaded either from
# the system libvulkan or from a libadrenotools handle that opens a custom driver (Mesa Turnip, other Qualcomm builds)
# in a linker namespace of its own. No libvulkan link: a call that misses volk fails to link instead of reaching the
# system driver. libadrenotools' hook libraries are loaded from the extracted nativeLibraryDir (app/build.gradle:
# useLegacyPackaging true).
set(tp "${upstream}/third_party")
add_subdirectory("${tp}/libadrenotools" adrenotools EXCLUDE_FROM_ALL)
add_library(volk STATIC "${tp}/volk/volk.c")
target_include_directories(volk PUBLIC "${tp}/volk")
target_compile_definitions(volk PUBLIC VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR LGPE_VOLK IMGUI_IMPL_VULKAN_USE_VOLK)

file(GLOB runtime CONFIGURE_DEPENDS "${rt}/*.c" "${rt}/hle/*.c" "${rt}/services/*.c"
    "${rt}/nvn/*.c" "${rt}/nvn/maxwell/*.c" "${rt}/nvn/vulkan/*.c" "${rt}/nvn/vulkan/*.cpp")
# The GLSL disk cache's version (maxwell/translate.c): a hash of the translator's sources, made again when one changes
file(GLOB maxwell_src CONFIGURE_DEPENDS "${rt}/nvn/maxwell/*.c" "${rt}/nvn/maxwell/*.h")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/maxwell_src_id.h"
    COMMAND "${CMAKE_COMMAND}" "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/maxwell_src_id.h" "-DSRCS=${maxwell_src}"
            -P "${CMAKE_CURRENT_LIST_DIR}/maxwell_src_id.cmake"
    DEPENDS ${maxwell_src} "${CMAKE_CURRENT_LIST_DIR}/maxwell_src_id.cmake"
    VERBATIM)
set_source_files_properties("${rt}/nvn/maxwell/translate.c" PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/maxwell_src_id.h")
set(ui "${rt}/ui/menu.mm" "${rt}/ui/settings_ui.mm" "${rt}/ui/osk.mm")
list(APPEND runtime "${rt}/platform/linux.c" "${rt}/platform/android_setup.c" ${ui})
set_source_files_properties(${ui} PROPERTIES LANGUAGE CXX)
add_library(lgpe SHARED ${runtime} "${CMAKE_CURRENT_BINARY_DIR}/smaa_hlsl.inc" "${CMAKE_CURRENT_BINARY_DIR}/maxwell_src_id.h"
    "${imgui}/imgui.cpp" "${imgui}/imgui_draw.cpp" "${imgui}/imgui_tables.cpp"
    "${imgui}/imgui_widgets.cpp" "${imgui}/backends/imgui_impl_sdl3.cpp"
    "${imgui}/backends/imgui_impl_vulkan.cpp")

target_include_directories(lgpe PRIVATE "${rt}" "${rt}/nvn" "${imgui}" "${imgui}/backends"
    "${upstream}/third_party/fidelityfx/include" "${smaa}/Textures" "${CMAKE_CURRENT_BINARY_DIR}"
    "${LGPE_FFMPEG}/include" "${LGPE_VMA}/include" "${LGPE_SHADERC_INCLUDE}")
# The game library this runtime loads (runtime/gamelib.h: its id, computed by tools/dev.py from the sources) and how the
# on-device setup builds it (runtime/gamebuild.c). Only those two files see them: a new id rebuilds two files.
set_source_files_properties("${rt}/gamelib.c" PROPERTIES COMPILE_DEFINITIONS "GAMELIB_ID=\"${LGPE_GAMELIB_ID}\"")
set_source_files_properties("${rt}/gamebuild.c" PROPERTIES COMPILE_DEFINITIONS
    "GAMELIB_CFLAGS=\"${LGPE_GAMELIB_CFLAGS}\";GAMELIB_UNOPTIMIZED=\"${LGPE_GAMELIB_UNOPTIMIZED}\";GAMELIB_ANDROID_API=${LGPE_GAMELIB_API}")
target_compile_options(lgpe PRIVATE -fno-strict-aliasing -Wno-format)
# dlopen resolves the separate game library's host imports from this runtime.
target_link_options(lgpe PRIVATE -Wl,-z,global -Wl,-z,nostart-stop-gc -Wl,--exclude-libs,ALL)
target_link_libraries(lgpe PRIVATE SDL3::SDL3 "${LGPE_SHADERC_LIBRARY}"
    "${LGPE_FFMPEG}/lib/libavformat.a" "${LGPE_FFMPEG}/lib/libavcodec.a"
    "${LGPE_FFMPEG}/lib/libswscale.a" "${LGPE_FFMPEG}/lib/libswresample.a"
    "${LGPE_FFMPEG}/lib/libavutil.a" volk adrenotools android log dl m)
add_dependencies(lgpe main_hook hook_impl file_redirect_hook gsl_alloc_hook)
# The NDK's C++ library next to the libraries that need it (ANDROID_STL=c++_shared: the runtime, SDL, the hooks)
add_custom_command(TARGET lgpe POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
    "${CMAKE_SYSROOT}/usr/lib/aarch64-linux-android/libc++_shared.so" "${LGPE_NATIVE_OUTPUT}/${ANDROID_ABI}/libc++_shared.so"
    VERBATIM)

# The setup's helper programs (runtime/gamesetup.c, gamebuild.c), shipped as lib*.so next to the libraries: Android
# runs programs only from the APK's native library folder. The compiler's are prebuilt (tools/clang_kit.py).
# Python: a launcher for the official CPython Android library (tools/android_kit.py unpacks its headers).
add_executable(lgpe_python "${CMAKE_CURRENT_LIST_DIR}/native/python_main.c")
target_include_directories(lgpe_python PRIVATE "${LGPE_KIT}/python-dev/include/python3.15")
target_link_libraries(lgpe_python PRIVATE "${LGPE_KIT}/python-dev/lib/libpython3.15.so")
# hactool (letsgo-recomp-main/third_party/hactool, LGPE-CHANGES.md): takes the ExeFS and RomFS out of an XCI / NSP.
set(hactool "${tp}/hactool")
set(hactool_sources save sha aes extkeys rsa npdm bktr kip packages pki pfs0 hfs0 nca0_romfs romfs utils nax0 nso lz4
    nca xci main filepath ConvertUTF cJSON lgpe_open)
list(TRANSFORM hactool_sources PREPEND "${hactool}/")
list(TRANSFORM hactool_sources APPEND ".c")
file(GLOB hactool_mbedtls "${hactool}/mbedtls/library/*.c")
add_executable(lgpe_hactool ${hactool_sources} ${hactool_mbedtls})
target_include_directories(lgpe_hactool PRIVATE "${hactool}/mbedtls/include")
# (hactool's Makefile flags; its own warnings are its upstream's)
target_compile_definitions(lgpe_hactool PRIVATE _BSD_SOURCE _POSIX_SOURCE _POSIX_C_SOURCE=200112L _DEFAULT_SOURCE
    _FILE_OFFSET_BITS=64)
target_compile_options(lgpe_hactool PRIVATE -std=gnu11 -O2 -w)
foreach(program lgpe_python lgpe_hactool)
    string(REPLACE "_" "-" name "lib${program}")
    set_target_properties(${program} PROPERTIES OUTPUT_NAME "${name}" SUFFIX ".so"
        RUNTIME_OUTPUT_DIRECTORY "${LGPE_NATIVE_OUTPUT}/${ANDROID_ABI}")
endforeach()
