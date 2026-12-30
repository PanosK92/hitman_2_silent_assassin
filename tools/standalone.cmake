# Only the locally built executable and redistributables go into the release.
# The first launch runs the same preparation tool used by the developer,
# against the player's own Steam copy, in an isolated Python installation.
set(hm2_preparation "${CMAKE_CURRENT_SOURCE_DIR}/.local/preparation")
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

hm2_dependency(python.zip
    "https://www.python.org/ftp/python/3.13.14/python-3.13.14-embed-amd64.zip"
    "90b4e5b9898b72d744650524bff92377c367f44bd5fbd09e3148656c080ad907")
hm2_dependency(unicorn.whl
    "https://files.pythonhosted.org/packages/70/3d/de7be9bd1addabe6d8a1369381f8a080400c349850e978689c5e18287957/unicorn-2.1.4-cp37-abi3-win_amd64.whl"
    "d7107500c64ce5c168fbff6bef9485b5db1350050036f4cea568650cf8bdbdf5")
hm2_dependency(unicorn-2.1.4.tar.gz
    "https://files.pythonhosted.org/packages/b2/1b/b4248aa8422e86de690cf8e85cf8feae4c33405a097d1ebe71570bdaa6f5/unicorn-2.1.4.tar.gz"
    "00567a70e323f749b419cd86bee4f9115beab7ebba32194581c090cbb7c59cff")
hm2_dependency(unicorn-license.txt
    "https://raw.githubusercontent.com/unicorn-engine/unicorn/2.1.4/COPYING"
    "6f04ae8364d0079a192b14635f4b1da294ce18724c034c39a6a41d1b09df6100")

# The client exposes the game's subscription check only through 32-bit Steam.dll.
# Run the helper from the temporary preparation folder on both Windows and Proton.
set(steam_check_dir "${CMAKE_CURRENT_BINARY_DIR}/steam-check")
set(steam_check "${steam_check_dir}/Release/steam_ownership.exe")
add_custom_command(OUTPUT "${steam_check}"
    COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_SOURCE_DIR}/tools/steam" -B "${steam_check_dir}"
            -G "${CMAKE_GENERATOR}" -A Win32
    COMMAND "${CMAKE_COMMAND}" --build "${steam_check_dir}" --config Release --target steam_ownership
    DEPENDS tools/steam/steam_ownership.cpp tools/steam/CMakeLists.txt
    VERBATIM)
set(prep_zip "${CMAKE_CURRENT_BINARY_DIR}/preparation.zip")
set(prep_rc "${CMAKE_CURRENT_BINARY_DIR}/standalone.rc")
add_custom_command(OUTPUT "${prep_zip}" "${prep_rc}"
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/bundle_prepare.py"
            "${hm2_preparation}" "${CMAKE_CURRENT_BINARY_DIR}" "$<TARGET_FILE:SDL3::SDL3-shared>" "${HM2_SDL}"
            "${steam_check}"
    DEPENDS tools/bundle_prepare.py tools/prepare.py "${steam_check}"
            "${hm2_preparation}/python.zip" "${hm2_preparation}/unicorn.whl"
            "${hm2_preparation}/unicorn-2.1.4.tar.gz" "${hm2_preparation}/unicorn-license.txt"
            "${HM2_SDL}/LICENSE.txt" "$<TARGET_FILE:SDL3::SDL3-shared>"
    VERBATIM)
target_sources(hitman_2_silent_assassin PRIVATE src/startup.cpp "${prep_rc}")
target_link_libraries(hitman_2_silent_assassin PRIVATE delayimp)
target_link_options(hitman_2_silent_assassin PRIVATE /DELAYLOAD:SDL3.dll)
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.ico" OR HM2_PUBLIC_ART)
    target_compile_definitions(hitman_2_silent_assassin PRIVATE HM2_PUBLIC_ART)
endif()
