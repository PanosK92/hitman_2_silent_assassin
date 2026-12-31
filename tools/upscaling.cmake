# Runtime libraries and notices are included in the executable. The SDK cache is build-only.
set(hm2_sdk "${CMAKE_CURRENT_SOURCE_DIR}/.local/upscaling")
function(hm2_vendor vendor file digest)
    set(path "${hm2_sdk}/${vendor}/${file}")
    if(EXISTS "${path}")
        file(SHA256 "${path}" found)
        if(found STREQUAL digest)
            return()
        endif()
    endif()
    get_filename_component(folder "${path}" DIRECTORY)
    file(MAKE_DIRECTORY "${folder}")
    file(DOWNLOAD "https://raw.githubusercontent.com/${${vendor}_source}/${file}" "${path}"
         EXPECTED_HASH "SHA256=${digest}" TLS_VERIFY ON)
endfunction()

set(dlss_source "NVIDIA/DLSS/v310.9.16")
hm2_vendor(dlss "include/nvsdk_ngx.h" "dc38e7467cf415379c9d12ae1b6e4a494c453ed92720fb53e92aecb523e7b848")
hm2_vendor(dlss "include/nvsdk_ngx_defs.h" "ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e")
hm2_vendor(dlss "include/nvsdk_ngx_params.h" "943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc")
hm2_vendor(dlss "include/nvsdk_ngx_helpers.h" "5bcbadfe7478b802cf6d3aca4dc5ddd7d0889b99726e69c63f9e9bd555f44471")
hm2_vendor(dlss "include/nvsdk_ngx_helpers_d3d.h" "ec75224f36ed6580baaf250fa83620405ad81a1d98c2c436654a0c9cf6a6b8ba")
hm2_vendor(dlss "lib/Windows_x86_64/rel/nvngx_dlss.dll" "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e")
hm2_vendor(dlss "LICENSE.txt" "d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0")
hm2_vendor(dlss "include/nvsdk_ngx_helpers_cuda.h" "f2851a76107bdf4fbcb7b261f3c35573c312d8ecb4bc18fb02d9e2cec7705042")
hm2_vendor(dlss "lib/Windows_x86_64/x64/nvsdk_ngx_s.lib" "7b9a5239c1145af5f645ab472aa066f9ea79db36ac819562312aae69d65f3765")
hm2_vendor(dlss "lib/Windows_x86_64/x64/nvsdk_ngx_s_dbg.lib" "d4beb60cfd83468ea1f58ac885c3e826011a1199e358ba159e7fa0604ace290e")

set(xess_source "intel/xess/v3.0.2")
hm2_vendor(xess "inc/xess/xess.h" "98dc435f5aed252d83a161fc1f86223f20c67eb863214fe3b5cb215a3f6e3319")
hm2_vendor(xess "inc/xess/xess_d3d12.h" "a582a60c3e39ee6fd6aa4871e23082cfb5ec510f98a19fc04acf7a7edb2f6b6c")
hm2_vendor(xess "bin/libxess.dll" "251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7")
# Frame generation and the low latency library it requires.
hm2_vendor(xess "inc/xess_fg/xefg_swapchain.h" "39f20fc1eef0b5d3fd41e25a2c5c04734d1a2cbdcf3f3da1c86cefef181ce976")
hm2_vendor(xess "inc/xess_fg/xefg_swapchain_d3d12.h" "1aa9a1c31214aaefb2c4ca4fd3bce29a166c8384148466d69f679ea554cf2dbc")
hm2_vendor(xess "inc/xell/xell.h" "0a65a677001edf473156e6ed1d6cf97150fa12ff9930811bbaf4613b080c11b2")
hm2_vendor(xess "inc/xell/xell_d3d12.h" "e3b07f2f3adc317416a6aaa2343ae9b56c7707a34bb0e56fbefea14463a76bce")
hm2_vendor(xess "bin/libxess_fg.dll" "ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27")
hm2_vendor(xess "bin/libxell.dll" "d2030dcd694fda8f2ec7e044b13e6db8f0b56d4ba9113a5efad334e3f3ded8c7")
hm2_vendor(xess "LICENSE.txt" "784be42c39a4a4d03cf85d88e15e59d75828fca773ce45b8dbfffbd7eaf208df")

set(fsr_source "GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0")
hm2_vendor(fsr "Kits/FidelityFX/api/include/ffx_api.h" "4d9dcf243ef5efbf03340a02f16b51a22053243a22e8a9a0b3ce91c26982b4bf")
hm2_vendor(fsr "Kits/FidelityFX/api/include/ffx_api_types.h" "53f07c113a9ba493f297656e4481b6539aed0afc9f3cc8da682aa477d270c46c")
hm2_vendor(fsr "Kits/FidelityFX/api/include/dx12/ffx_api_dx12.h" "c9afbc3c4c673723e9e5369a666f0ff54560543b5a93537f8ff453bf1c3bf530")
hm2_vendor(fsr "Kits/FidelityFX/upscalers/include/ffx_upscale.h" "13091e7fe5fd9c82b1fb7c044b9f08f664d9653f599d2ea500738709236fca4d")
hm2_vendor(fsr "Kits/FidelityFX/api/include/ffx_api_loader.h" "18d1901dbbc881e8131b91c65ad44bb3b4a1de6c31435d5b75236f16727ba80e")
hm2_vendor(fsr "Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h" "bc78a18aa95f5157b4699b0602700592b624788c5bc55d1762cb46a1b6557ca1")
hm2_vendor(fsr "Kits/FidelityFX/framegeneration/include/ffx_framegeneration_api_types.h" "396596af3df63310674e8036abd2ad0fcd061e61334e7a2c76653a2be3c686b4")
hm2_vendor(fsr "Kits/FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h" "8ddb1cb78f83caf3598509df4968e84c851504cd6c00d9923261a5fc2c7ef0ed")
hm2_vendor(fsr "Kits/FidelityFX/signedbin/amd_fidelityfx_framegeneration_dx12.dll" "e6843252f58b0341a0d80f6a20bc0d840643ee95bc48c22cac08745344577bb6")
hm2_vendor(fsr "docs/license.md" "410f9c138e766e846acf2dc93db768198def0293a017d7e3296815b451688dbe")
hm2_vendor(fsr "Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_dx12.dll" "aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace")


# DLSS frame generation runs through Streamline, whose signed runtime only ships in its release archive.
set(hm2_streamline "${hm2_sdk}/streamline")
set(hm2_streamline_files
    "bin/nvngx_dlssg.dll" "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7"
    "bin/sl.common.dll" "38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75"
    "bin/sl.dlss_g.dll" "3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f"
    "bin/sl.interposer.dll" "b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf"
    "bin/sl.pcl.dll" "5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770"
    "bin/sl.reflex.dll" "443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122"
    "bin/reflex.license.txt" "ebf83c07fb3b2939908c3795d887afde3161c89a28ba391724efc784ce1bdabe"
    "license.txt" "7b6f23e7d6f3ad6292f9308d2b42cdc3d82ae4e9b2abb55f230279d83bedd43d"
    "3rd-party-licenses.md" "cb251639994465f31d2178c16acedf1ff4f9cef1c370a09782ed36d4c86c1dca")
function(hm2_check_streamline result)
    set(files ${hm2_streamline_files})
    set(ready TRUE)
    if(NOT EXISTS "${hm2_streamline}/include/sl_dlss_g.h")
        set(ready FALSE)
    endif()
    while(files)
        list(POP_FRONT files file digest)
        set(found "")
        if(EXISTS "${hm2_streamline}/${file}")
            file(SHA256 "${hm2_streamline}/${file}" found)
        endif()
        if(NOT found STREQUAL digest)
            set(ready FALSE)
        endif()
    endwhile()
    set(${result} ${ready} PARENT_SCOPE)
endfunction()
hm2_check_streamline(hm2_streamline_ready)
if(NOT hm2_streamline_ready)
    message(STATUS "Downloading NVIDIA Streamline 2.14.16 (276 MB)")
    set(archive "${hm2_streamline}/streamline.zip")
    set(unpacked "${hm2_streamline}/unpacked")
    file(DOWNLOAD "https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip" "${archive}"
         EXPECTED_HASH "SHA256=32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b" TLS_VERIFY ON)
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${unpacked}" PATTERNS "include/*" "bin/x64/*" "license.txt" "3rd-party-licenses.md")
    file(COPY "${unpacked}/include" "${unpacked}/license.txt" "${unpacked}/3rd-party-licenses.md" DESTINATION "${hm2_streamline}")
    foreach(name nvngx_dlssg.dll sl.common.dll sl.dlss_g.dll sl.interposer.dll sl.pcl.dll sl.reflex.dll reflex.license.txt)
        file(COPY "${unpacked}/bin/x64/${name}" DESTINATION "${hm2_streamline}/bin")
    endforeach()
    file(REMOVE_RECURSE "${unpacked}")
    file(REMOVE "${archive}")
    hm2_check_streamline(hm2_streamline_ready)
    if(NOT hm2_streamline_ready)
        message(FATAL_ERROR "The Streamline archive does not hold the expected files")
    endif()
endif()

set(hm2_fsr "${hm2_sdk}/fsr/Kits/FidelityFX")
target_include_directories(hitman_2_silent_assassin SYSTEM PRIVATE "${hm2_sdk}/dlss/include"
    "${hm2_sdk}/xess/inc" "${hm2_fsr}/api/include" "${hm2_fsr}/upscalers/include"
    "${hm2_fsr}/framegeneration/include" "${hm2_streamline}/include")
target_link_libraries(hitman_2_silent_assassin PRIVATE optimized "${hm2_sdk}/dlss/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib"
    debug "${hm2_sdk}/dlss/lib/Windows_x86_64/x64/nvsdk_ngx_s_dbg.lib")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/resources/upscaling.rc.in" "${CMAKE_CURRENT_BINARY_DIR}/upscaling.rc" @ONLY)
target_sources(hitman_2_silent_assassin PRIVATE src/upscaling.cpp
    src/frame_generation.cpp src/frame_generation_dlss.cpp src/frame_generation_xess.cpp src/frame_generation_fsr.cpp "${CMAKE_CURRENT_BINARY_DIR}/upscaling.rc")
