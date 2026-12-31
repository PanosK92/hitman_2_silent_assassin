cmake_minimum_required(VERSION 3.24)
set(CMAKE_CONFIGURATION_TYPES "Debug;Release" CACHE STRING "Visual Studio configurations" FORCE)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# Windows compiles its resource scripts; Linux carries the same files through an assembly file.
if(CMAKE_HOST_WIN32)
    set(hm2_resources RC)
else()
    set(hm2_resources ASM)
endif()
project(hitman_2_silent_assassin LANGUAGES C CXX ${hm2_resources})
if(NOT WIN32 AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
option(HM2_PUBLISH "Refresh the local playable package after building" ON)
file(READ "${CMAKE_SOURCE_DIR}/VERSION" hm2_default_version)
string(STRIP "${hm2_default_version}" hm2_default_version)
if(NOT DEFINED HM2_VERSION)
    set(HM2_VERSION "${hm2_default_version}")
    if(EXISTS "${CMAKE_SOURCE_DIR}/.git")
        find_package(Git QUIET)
        if(GIT_FOUND)
            execute_process(COMMAND "${GIT_EXECUTABLE}" describe --tags --exact-match HEAD
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}" OUTPUT_VARIABLE hm2_tag OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            if(hm2_tag MATCHES "^v([0-9]+[.][0-9]+)$")
                set(HM2_VERSION "${CMAKE_MATCH_1}")
            endif()
        endif()
    endif()
endif()
if(NOT HM2_VERSION MATCHES "^[0-9]+[.][0-9]+$")
    message(FATAL_ERROR "Expected HM2_VERSION in major.minor format")
endif()

if(WIN32)
    set(HM2_SDL "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.18" CACHE PATH "SDL3 development package")
else()
    # tools/build_sdl_linux.sh makes it: static, with the same patches as the Windows library.
    set(HM2_SDL "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.18-linux" CACHE PATH "SDL3 development package")
endif()
list(PREPEND CMAKE_PREFIX_PATH "${HM2_SDL}")
find_package(SDL3 3.4 CONFIG REQUIRED)
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import capstone" RESULT_VARIABLE no_capstone OUTPUT_QUIET ERROR_QUIET)
if(no_capstone)
    message(FATAL_ERROR "${Python3_EXECUTABLE} has no capstone package, which the translator needs; tools/build.ps1 picks a Python that has it")
endif()
# The x86 translator, CPU runtime and Windows guest runtime are shared with the other x86 ports.
set(hm2_shared "${CMAKE_SOURCE_DIR}/../../..")
if(NOT EXISTS "${hm2_shared}/tools/x86/win32/imports.cpp" OR NOT EXISTS "${hm2_shared}/launcher/CMakeLists.txt")
    set(hm2_shared "${CMAKE_SOURCE_DIR}")
endif()
set(X86_DIR "${hm2_shared}/tools/x86" CACHE PATH "Shared x86 translator and runtime")
set(RECOMPILATIONS_LAUNCHER_DIR "${hm2_shared}/launcher" CACHE PATH "Shared launcher")

set(HM2_COMPILER_JOBS "" CACHE STRING "Number of MSVC compiler processes per project")
if(MSVC)
    add_compile_options(/utf-8 /bigobj /MP${HM2_COMPILER_JOBS} /Zc:char8_t-)
    add_compile_definitions(NOMINMAX $<$<COMPILE_LANGUAGE:CXX>:WIN32_LEAN_AND_MEAN> _CRT_SECURE_NO_WARNINGS)
else()
    # Guest memory is read through any type, its integers wrap, and its floating point must not be fused or reordered.
    add_compile_options(-fno-strict-aliasing -fwrapv -ffp-contract=off
        "$<$<COMPILE_LANGUAGE:CXX>:-fno-char8_t;-include;${CMAKE_SOURCE_DIR}/src/linux/compat/msvc.h>")
endif()

# Each original module is translated into its own library. tools/prepare.py writes the unpacked hitman2.exe.
function(translate_module name file)
    set(input "${CMAKE_SOURCE_DIR}/original/${file}")
    set(out "${CMAKE_BINARY_DIR}/generated/${name}")
    set(stamp "${out}/translation.stamp")
    set(seeds "${CMAKE_SOURCE_DIR}/analysis/seeds_${name}.txt")
    set(sources "${out}/code_pages.cpp")
    foreach(chunk RANGE 63)
        string(REGEX REPLACE "^(.)$" "00\\1" chunk_name "${chunk}")
        string(REGEX REPLACE "^(..)$" "0\\1" chunk_name "${chunk_name}")
        list(APPEND sources "${out}/code_${chunk_name}.cpp")
    endforeach()
    add_custom_command(OUTPUT "${stamp}"
        COMMAND "${Python3_EXECUTABLE}" -B "${X86_DIR}/translate.py" "${input}" "${seeds}" --out "${out}" --module ${name} ${ARGN}
        COMMAND ${CMAKE_COMMAND} -E touch "${stamp}"
        DEPENDS "${X86_DIR}/translate.py" "${input}" "${seeds}"
        COMMENT "Translating ${file}"
        VERBATIM)
    add_custom_target(translate_${name} DEPENDS "${stamp}")
    set_source_files_properties(${sources} PROPERTIES GENERATED TRUE)
    add_library(translated_${name} STATIC ${sources})
    add_dependencies(translated_${name} translate_${name})
    target_include_directories(translated_${name} PRIVATE "${X86_DIR}")
    # The generated pages are large switch statements over guest code; keep them fast to compile.
    if(MSVC)
        target_compile_options(translated_${name} PRIVATE /W0 /Ob1)
    else()
        target_compile_options(translated_${name} PRIVATE -w -O2)
    endif()
endfunction()
translate_module(hitman2 hitman2_unpacked.exe --packed-pointers)
translate_module(render_d3d RenderD3D.dll)
translate_module(jpegdll jpegdll.dll --rebase 0x11000000)
translate_module(p5dll p5dll.dll --rebase 0x12000000)

add_subdirectory("${RECOMPILATIONS_LAUNCHER_DIR}" "${CMAKE_BINARY_DIR}/launcher")

# Read the installed scene's PRM and embedded TrueType font without a runtime ZIP dependency.
include(FetchContent)
FetchContent_Declare(miniz
    URL https://codeload.github.com/richgel999/miniz/zip/refs/tags/3.0.2
    URL_HASH SHA256=1b4fac7144a64d8d26c4642c25bd5b237599071eaf7c12fc6eaff294af31e931
    SOURCE_SUBDIR no_subproject)
FetchContent_MakeAvailable(miniz)
file(CONFIGURE OUTPUT "${miniz_BINARY_DIR}/miniz_export.h" CONTENT "#define MINIZ_EXPORT\n")
add_library(hm2_miniz STATIC "${miniz_SOURCE_DIR}/miniz.c" "${miniz_SOURCE_DIR}/miniz_tinfl.c" "${miniz_SOURCE_DIR}/miniz_tdef.c" "${miniz_SOURCE_DIR}/miniz_zip.c")
target_include_directories(hm2_miniz PUBLIC "${miniz_SOURCE_DIR}" "${miniz_BINARY_DIR}")
target_compile_definitions(hm2_miniz PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
configure_file("${miniz_SOURCE_DIR}/LICENSE" "${CMAKE_CURRENT_BINARY_DIR}/miniz_license.txt" COPYONLY)

# Vertex order and detail levels of the remastered models.
FetchContent_Declare(meshoptimizer
    URL https://codeload.github.com/zeux/meshoptimizer/zip/refs/tags/v1.3
    URL_HASH SHA256=5dd9e840781cd4b30105a7fc03617418dad3638daf5b1a878511ec5d57631ea8)
FetchContent_MakeAvailable(meshoptimizer)
configure_file("${meshoptimizer_SOURCE_DIR}/LICENSE.md" "${CMAKE_CURRENT_BINARY_DIR}/meshoptimizer_license.txt" COPYONLY)

add_executable(hitman_2_silent_assassin
    src/cheats.cpp src/finish.cpp
    src/wheel.cpp src/wheel_clock.cpp
    src/gauntlet.cpp src/impacts.cpp src/injury.cpp src/bullets.cpp src/gear.cpp src/disguises.cpp src/carry.cpp src/sling.cpp src/animations.cpp src/focus.cpp src/training.cpp src/models.cpp src/render_lighting.cpp
    src/main.cpp src/fonts.cpp src/launcher.cpp src/settings.cpp src/game.cpp src/threads.cpp src/seh.cpp src/files.cpp src/uncensored.cpp src/confession.cpp src/kernel32.cpp src/user32.cpp src/dinput.cpp src/dsound.cpp src/reverb.cpp src/menu.cpp src/camera.cpp src/occluders.cpp src/navigation.cpp src/textures.cpp src/d3d8.cpp src/gpu.cpp src/terrain.cpp src/frame_stats.cpp src/host.cpp
    "${X86_DIR}/cpu.cpp" "${X86_DIR}/win32/memory.cpp" "${X86_DIR}/win32/imports.cpp")
set(hm2_scripts resources/app.rc)
if(WIN32)
    target_sources(hitman_2_silent_assassin PRIVATE resources/app.rc)
    include(tools/upscaling.cmake)
    include(tools/standalone.cmake)
else()
    include(tools/linux.cmake)
endif()
# The GitHub release is the executable alone, so the Gurdwara restoration files travel inside it.
set(hm2_uncensored "${CMAKE_SOURCE_DIR}/.local/uncensored/files_1.01")
if(EXISTS "${hm2_uncensored}/streams.wav")
    set(hm2_uncensored_zip "${CMAKE_CURRENT_BINARY_DIR}/uncensored.zip")
    set(hm2_uncensored_rc "${CMAKE_CURRENT_BINARY_DIR}/uncensored.rc")
    execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/pack_uncensored.py" "${hm2_uncensored}" "${CMAKE_CURRENT_BINARY_DIR}" COMMAND_ERROR_IS_FATAL ANY)
    add_custom_command(OUTPUT "${hm2_uncensored_zip}" "${hm2_uncensored_rc}"
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/pack_uncensored.py" "${hm2_uncensored}" "${CMAKE_CURRENT_BINARY_DIR}"
        DEPENDS tools/pack_uncensored.py
                "${hm2_uncensored}/streams.wav"
                "${hm2_uncensored}/Scenes/C6-1/C6-1_Briefing.WHD" "${hm2_uncensored}/Scenes/C6-1/C6-1_Briefing.ZIP"
                "${hm2_uncensored}/Scenes/C6-1/C6-1__LOAD.ZIP"
                "${hm2_uncensored}/Scenes/C6-1/C6-1__MAIN.WAV" "${hm2_uncensored}/Scenes/C6-1/C6-1__MAIN.WHD" "${hm2_uncensored}/Scenes/C6-1/C6-1__MAIN.ZIP"
                "${hm2_uncensored}/Scenes/C6-2/C6-2_Briefing.WHD" "${hm2_uncensored}/Scenes/C6-2/C6-2_Briefing.ZIP"
                "${hm2_uncensored}/Scenes/C6-2/C6-2_CUT_CultLeader.ZIP" "${hm2_uncensored}/Scenes/C6-2/C6-2__LOAD.ZIP"
                "${hm2_uncensored}/Scenes/C6-2/C6-2__MAIN.WHD" "${hm2_uncensored}/Scenes/C6-2/C6-2__MAIN.ZIP"
                "${hm2_uncensored}/Scenes/C6-3/C6-3_Briefing.WHD" "${hm2_uncensored}/Scenes/C6-3/C6-3_Briefing.ZIP"
                "${hm2_uncensored}/Scenes/C6-3/C6-3_CUT_UNFindsNuke.WHD" "${hm2_uncensored}/Scenes/C6-3/C6-3_CUT_UNFindsNuke.ZIP"
                "${hm2_uncensored}/Scenes/C6-3/C6-3__LOAD.ZIP"
                "${hm2_uncensored}/Scenes/C6-3/C6-3__MAIN.WHD" "${hm2_uncensored}/Scenes/C6-3/C6-3__MAIN.ZIP"
        VERBATIM)
    list(APPEND hm2_scripts "${hm2_uncensored_rc}")
    if(WIN32)
        target_sources(hitman_2_silent_assassin PRIVATE "${hm2_uncensored_rc}")
        set_source_files_properties("${hm2_uncensored_rc}" PROPERTIES OBJECT_DEPENDS "${hm2_uncensored_zip}")
    endif()
endif()
target_compile_definitions(hitman_2_silent_assassin PRIVATE HM2_VERSION="${HM2_VERSION}")
if(WIN32)
    target_sources(hitman_2_silent_assassin PRIVATE src/release.cpp src/crash.cpp)
    target_link_libraries(hitman_2_silent_assassin PRIVATE winhttp bcrypt dbghelp dxgi comctl32 shell32 ole32)
    target_compile_options(hitman_2_silent_assassin PRIVATE $<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:CXX>>:/Zi>)
    target_link_options(hitman_2_silent_assassin PRIVATE "$<$<CONFIG:Release>:/DEBUG:FULL;/OPT:REF;/OPT:ICF>")
    option(HM2_PUBLIC_SYMBOLS "Create a stripped symbol artifact for crash triage" OFF)
    # Spell out the CodeView name. MSBuild escapes percent signs in linker options.
    if(HM2_PUBLIC_SYMBOLS)
        target_link_options(hitman_2_silent_assassin PRIVATE
            "/PDBALTPATH:hitman_2_silent_assassin.public.pdb"
            "/PDBSTRIPPED:${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/hitman_2_silent_assassin.public.pdb")
    else()
        target_link_options(hitman_2_silent_assassin PRIVATE "/PDBALTPATH:hitman_2_silent_assassin.pdb")
    endif()
    target_sources(hitman_2_silent_assassin PRIVATE src/aether.cpp)
    target_link_libraries(hitman_2_silent_assassin PRIVATE d3d12)
endif()
# The drawing shaders are compiled into the executable: DXIL (signed, by the Windows SDK's dxc) for Direct3D 12 and
# SPIR-V (by the Vulkan SDK's dxc, which has the SPIR-V back end) for Vulkan.
set(HM2_SHADERS "${CMAKE_CURRENT_BINARY_DIR}/generated/shaders")
file(GLOB hm2_dxc_hints "C:/Program Files (x86)/Windows Kits/10/bin/*/x64")
list(SORT hm2_dxc_hints COMPARE NATURAL ORDER DESCENDING)
if(WIN32)
    find_program(HM2_DXC NAMES dxc HINTS ${hm2_dxc_hints} NO_DEFAULT_PATH REQUIRED)
endif()
file(GLOB hm2_vulkan_hints "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin" "C:/VulkanSDK/*/Bin" "${CMAKE_SOURCE_DIR}/.local/dxc-linux/bin")
list(SORT hm2_vulkan_hints COMPARE NATURAL ORDER DESCENDING)
find_program(HM2_DXC_SPIRV NAMES dxc HINTS ${hm2_vulkan_hints} NO_DEFAULT_PATH REQUIRED)
if(WIN32)
    # Aether uses inline DXR queries. Ship the signed compute programs inside the executable.
    file(GLOB hm2_aether_sources CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/shaders/aether/*.hlsl")
    foreach(shader IN ITEMS rt_gi_probe_place rt_gi_probe_trace rt_gi_probe_filter rt_gi_integrate rt_gi_temporal rt_gi_denoise)
        set(header "${HM2_SHADERS}/${shader}_dxil.h")
        add_custom_command(OUTPUT "${header}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${HM2_SHADERS}"
            COMMAND "${HM2_DXC}" -T cs_6_5 -E main_cs -O3 -Fh "${header}" -Vn ${shader}_dxil "${CMAKE_SOURCE_DIR}/src/shaders/aether/${shader}.hlsl"
            DEPENDS ${hm2_aether_sources}
            VERBATIM)
        target_sources(hitman_2_silent_assassin PRIVATE "${header}")
    endforeach()
endif()
file(GLOB hm2_shader_includes CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/shaders/*.hlsli" "${CMAKE_SOURCE_DIR}/src/shaders/cortao/*.h")
foreach(shader IN ITEMS upscale_prepare terrain compress fixed_vertex fixed_fragment screen_vertex bloom_down bloom_up tone_map motion_blur present occlusion_prepass occlusion_main occlusion_temporal occlusion_denoise light_world screen_shadow volumetric_lighting sky_light shadow_vertex shadow_fragment shadow_opaque)
    if(shader MATCHES "vertex")
        set(profile vs_6_0)
    elseif(shader MATCHES "upscale_prepare|terrain|compress|screen_shadow|volumetric_lighting|sky_light|occlusion_(prepass|main|temporal|denoise)")
        set(profile cs_6_0)
    else()
        set(profile ps_6_0)
    endif()
    set(source "${CMAKE_SOURCE_DIR}/src/shaders/${shader}.hlsl")
    if(WIN32)
        set(dxil COMMAND "${HM2_DXC}" -T ${profile} -E main -O3 -Wno-ignored-attributes -Fh "${HM2_SHADERS}/${shader}_dxil.h" -Vn ${shader}_dxil "${source}")
    else()
        # Never used without Direct3D 12, but the renderer names both forms of every shader.
        set(dxil COMMAND ${CMAKE_COMMAND} -E echo "const unsigned char ${shader}_dxil[1] = {}$<SEMICOLON>" > "${HM2_SHADERS}/${shader}_dxil.h")
    endif()
    add_custom_command(OUTPUT "${HM2_SHADERS}/${shader}_dxil.h" "${HM2_SHADERS}/${shader}_spirv.h"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${HM2_SHADERS}"
        ${dxil}
        COMMAND "${HM2_DXC_SPIRV}" -T ${profile} -E main -O3 -spirv -Fh "${HM2_SHADERS}/${shader}_spirv.h" -Vn ${shader}_spirv "${source}"
        DEPENDS "${source}" ${hm2_shader_includes}
        VERBATIM)
    target_sources(hitman_2_silent_assassin PRIVATE "${HM2_SHADERS}/${shader}_dxil.h" "${HM2_SHADERS}/${shader}_spirv.h")
endforeach()
# The instanced particle path requires native DXIL double precision.
set(dxil COMMAND "${HM2_DXC}" -T vs_6_0 -E main -O3 -D PARTICLE_VERTEX=1 -Fh "${HM2_SHADERS}/particle_vertex_dxil.h" -Vn particle_vertex_dxil "${CMAKE_SOURCE_DIR}/src/shaders/fixed_vertex.hlsl")
if(NOT WIN32)
    set(dxil COMMAND ${CMAKE_COMMAND} -E echo "const unsigned char particle_vertex_dxil[1] = {}$<SEMICOLON>" > "${HM2_SHADERS}/particle_vertex_dxil.h")
endif()
add_custom_command(OUTPUT "${HM2_SHADERS}/particle_vertex_dxil.h"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${HM2_SHADERS}"
    ${dxil}
    DEPENDS "${CMAKE_SOURCE_DIR}/src/shaders/fixed_vertex.hlsl" ${hm2_shader_includes}
    VERBATIM)
target_sources(hitman_2_silent_assassin PRIVATE "${HM2_SHADERS}/particle_vertex_dxil.h")
target_include_directories(hitman_2_silent_assassin PRIVATE src resources "${CMAKE_CURRENT_BINARY_DIR}" "${X86_DIR}" "${X86_DIR}/win32" "${HM2_SHADERS}")
if(MSVC)
    target_compile_options(hitman_2_silent_assassin PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4>)
endif()
target_link_libraries(hitman_2_silent_assassin PRIVATE hm2_miniz meshoptimizer $<$<BOOL:${WIN32}>:gdi32> recompilations::launcher SDL3::SDL3 translated_hitman2 translated_render_d3d translated_jpegdll translated_p5dll)
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT hitman_2_silent_assassin)
if(HM2_PUBLISH AND WIN32)
    add_custom_command(TARGET hitman_2_silent_assassin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/../binaries/textures"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:hitman_2_silent_assassin>" "${CMAKE_SOURCE_DIR}/../binaries"
        VERBATIM)
endif()
if(NOT WIN32)
    hm2_embed(${hm2_scripts})
endif()
