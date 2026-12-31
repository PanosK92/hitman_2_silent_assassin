# The Linux side of the program: src/linux answers the few Windows calls the port makes, and Vulkan draws.
file(GLOB hm2_linux_sources CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/linux/*.cpp")
target_sources(hitman_2_silent_assassin PRIVATE ${hm2_linux_sources})
target_include_directories(hitman_2_silent_assassin PRIVATE src/linux/compat)
target_link_libraries(hitman_2_silent_assassin PRIVATE ${CMAKE_DL_LIBS} pthread -l:libatomic.a)
# Older distributions have an older C++ library, so it travels along. Line tables let addr2line read a crash report.
target_link_options(hitman_2_silent_assassin PRIVATE -static-libgcc -static-libstdc++)
target_compile_options(hitman_2_silent_assassin PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-g1>)
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/resources/app.ico" OR HM2_PUBLIC_ART)
    set(hm2_embed_options --define HM2_PUBLIC_ART)
endif()

# The vector maths of the Windows SDK, from its public source.
FetchContent_Declare(directx_math
    URL https://codeload.github.com/microsoft/DirectXMath/zip/refs/tags/apr2025
    URL_HASH SHA256=cef977ceb1ddb07cd864ba8498e4b205ce2ba9b45a215aad32e9d1a1e7bf00ae
    SOURCE_SUBDIR no_subproject)
FetchContent_MakeAvailable(directx_math)
target_include_directories(hitman_2_silent_assassin SYSTEM PRIVATE "${directx_math_SOURCE_DIR}/Inc")

# The first launch runs tools/prepare.py against the player's own Steam copy, with the system's Python and this emulator.
set(hm2_preparation "${CMAKE_SOURCE_DIR}/.local/preparation")
file(MAKE_DIRECTORY "${hm2_preparation}")
function(hm2_dependency file url digest)
    set(path "${hm2_preparation}/${file}")
    if(EXISTS "${path}")
        file(SHA256 "${path}" found)
        if(found STREQUAL digest)
            return()
        endif()
    endif()
    file(DOWNLOAD "${url}" "${path}" EXPECTED_HASH "SHA256=${digest}" TLS_VERIFY ON)
endfunction()
hm2_dependency(unicorn-linux.whl
    "https://files.pythonhosted.org/packages/e7/df/ded5e3684c2d7600b30cc8a7530277b8cb36644a1a9d34cade7ebb45604c/unicorn-2.1.4-cp37-abi3-manylinux_2_17_x86_64.manylinux2014_x86_64.whl"
    "9d6e6dea140560de4ebd8446661f7ef84a357d428c14a3ef09dacd306ec8c239")
hm2_dependency(unicorn-2.1.4.tar.gz
    "https://files.pythonhosted.org/packages/b2/1b/b4248aa8422e86de690cf8e85cf8feae4c33405a097d1ebe71570bdaa6f5/unicorn-2.1.4.tar.gz"
    "00567a70e323f749b419cd86bee4f9115beab7ebba32194581c090cbb7c59cff")
hm2_dependency(unicorn-license.txt
    "https://raw.githubusercontent.com/unicorn-engine/unicorn/2.1.4/COPYING"
    "6f04ae8364d0079a192b14635f4b1da294ce18724c034c39a6a41d1b09df6100")

# Puts the files of the resource scripts, and those of the first launch, into the program.
function(hm2_embed)
    execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/bundle_prepare.py" --linux
        "${hm2_preparation}" "${CMAKE_CURRENT_BINARY_DIR}" "${HM2_SDL}" "${CMAKE_SOURCE_DIR}/resources/linux" COMMAND_ERROR_IS_FATAL ANY)
    file(GLOB_RECURSE files CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/resources/*")
    set(embedded "${CMAKE_CURRENT_BINARY_DIR}/embedded")
    set(preparation "${CMAKE_CURRENT_BINARY_DIR}/standalone.rc")
    add_custom_command(OUTPUT "${embedded}/embedded.S" "${embedded}/embedded.cpp"
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/bundle_prepare.py" --linux
                "${hm2_preparation}" "${CMAKE_CURRENT_BINARY_DIR}" "${HM2_SDL}" "${CMAKE_SOURCE_DIR}/resources/linux"
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/embed_resources.py" ${ARGN} "${preparation}"
                --out "${embedded}" --include "${CMAKE_CURRENT_BINARY_DIR}" ${hm2_embed_options}
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        DEPENDS tools/embed_resources.py tools/bundle_prepare.py tools/prepare.py ${files} ${ARGN}
        VERBATIM)
    target_sources(hitman_2_silent_assassin PRIVATE "${embedded}/embedded.S" "${embedded}/embedded.cpp")
endfunction()
