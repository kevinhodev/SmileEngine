# Biblioteca estatica da engine - SmileEngine

# === DXR 1.2 / Opacity Micromaps ==============================================================
# OMM nao possui fallback na Smile: configure falha cedo se os SDKs necessarios nao estiverem
# presentes. O baker CPU oficial da NVIDIA gera os micro-mapas no load; DirectXTex converte
# inclusive albedo BC3/BC7 para o plano FP32 de alpha consumido pelo baker.
set(SMILE_OMM_ROOT "D:/Engines/OMM" CACHE PATH "Raiz do NVIDIA Opacity Micro-Map SDK")
set(SMILE_DIRECTXTEX_ROOT "D:/Engines/DirectXTex" CACHE PATH "Raiz do Microsoft DirectXTex")

if(NOT EXISTS "${SMILE_AGILITY_SDK_ROOT}/build/native/include/d3d12.h")
    message(FATAL_ERROR "Agility SDK 1.619.5+ ausente: ${SMILE_AGILITY_SDK_ROOT}")
endif()
if(NOT EXISTS "${SMILE_OMM_ROOT}/libraries/omm-lib/include/omm.hpp")
    message(FATAL_ERROR "NVIDIA OMM SDK ausente: ${SMILE_OMM_ROOT}")
endif()
if(NOT EXISTS "${SMILE_DIRECTXTEX_ROOT}/DirectXTex/DirectXTex.h")
    message(FATAL_ERROR "DirectXTex ausente: ${SMILE_DIRECTXTEX_ROOT}")
endif()

set(OMM_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(OMM_BUILD_VIEWER OFF CACHE BOOL "" FORCE)
set(OMM_BUILD_OMM_GPU_NVRHI OFF CACHE BOOL "" FORCE)
set(OMM_ENABLE_PRECOMPILED_SHADERS_DXIL OFF CACHE BOOL "" FORCE)
set(OMM_ENABLE_PRECOMPILED_SHADERS_SPIRV OFF CACHE BOOL "" FORCE)
set(OMM_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
set(OMM_LIB_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory("${SMILE_OMM_ROOT}" "${CMAKE_BINARY_DIR}/third_party/omm" EXCLUDE_FROM_ALL)

set(_smile_build_testing "${BUILD_TESTING}")
set(BUILD_TESTING OFF)
set(BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
set(BUILD_DX11 OFF CACHE BOOL "" FORCE)
set(BUILD_DX12 OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BC_USE_OPENMP ON CACHE BOOL "" FORCE)
add_subdirectory("${SMILE_DIRECTXTEX_ROOT}" "${CMAKE_BINARY_DIR}/third_party/directxtex"
                 EXCLUDE_FROM_ALL)
set(BUILD_TESTING "${_smile_build_testing}")

# Gera VersionInfo.h a partir do template (.in) com as macros definidas no CMake raiz.
# Este aqui e o do CONFIGURE, e existe so para o arquivo ja estar em disco quando o CMake monta
# a lista de fontes. O valor que vale e o carimbado a cada build pelo alvo abaixo.
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/Include/Smile/Core/VersionInfo.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/Smile/Core/VersionInfo.h
    @ONLY
)

# Recarimba o header a cada build, para o SMILE_BUILD_COMMIT nao envelhecer — ver
# cmake/StampVersion.cmake. O configure_file la dentro so reescreve quando o conteudo muda, entao
# builds consecutivos sem commit novo nao recompilam nada.
add_custom_target(SmileVersionStamp
    COMMAND ${CMAKE_COMMAND}
        -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/Include/Smile/Core/VersionInfo.h.in
        -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/Smile/Core/VersionInfo.h
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DSMILE_VERSION_MAJOR=${SMILE_VERSION_MAJOR}
        -DSMILE_VERSION_MINOR=${SMILE_VERSION_MINOR}
        -DSMILE_VERSION_PATCH=${SMILE_VERSION_PATCH}
        -DSMILE_BUILD_NUMBER=${SMILE_BUILD_NUMBER}
        -DSMILE_BUILD_DATE=${SMILE_BUILD_DATE}
        -P ${CMAKE_SOURCE_DIR}/cmake/StampVersion.cmake
    COMMENT "Carimbando VersionInfo.h com o commit da build"
    VERBATIM
)

# Manifesto por dominio. Alem de alimentar o target, ele agrupa .h/.cpp juntos no
# Visual Studio e falha no configure se algum arquivo ficar sem classificacao.
include(cmake/SmileEngineSources.cmake)

# Header gerado pelo configure_file - listado a parte porque vive em CMAKE_BINARY_DIR
set(ENGINE_GENERATED_HEADERS
    ${CMAKE_CURRENT_BINARY_DIR}/generated/Smile/Core/VersionInfo.h
)

add_library(SmileEngine STATIC
    ${SMILE_ENGINE_FILES}
    ${ENGINE_GENERATED_HEADERS}
)
source_group("Generated" FILES ${ENGINE_GENERATED_HEADERS})

# O carimbo tem de rodar ANTES de compilar qualquer .cpp que inclua o VersionInfo.h.
add_dependencies(SmileEngine SmileVersionStamp)

# Fonte vendorado: mantem os avisos da engine acionaveis sem editar a biblioteca externa.
set_source_files_properties(
    ThirdParty/D3D12MA/D3D12MemAlloc.cpp
    PROPERTIES COMPILE_OPTIONS "/W0"
)

target_include_directories(SmileEngine
    BEFORE PUBLIC
        # Tem de preceder o Windows SDK: estes headers contem DXR 1.2 / OMM.
        ${SMILE_AGILITY_SDK_ROOT}/build/native/include
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty
)

# Diretorio dos shaders compilados, exposto como compile definition
target_compile_definitions(SmileEngine
    PUBLIC
        SMILE_SHADER_DIR="${SMILE_SHADER_OUTPUT_DIR}"
        # Ferramenta de diagnostico (captura de descritores para o AllocBench) so em build de
        # desenvolvimento: em Release ela escreveria um arquivo a cada resize dentro do jogo
        # do usuario final, que e efeito colateral que ninguem pediu.
        $<$<CONFIG:Debug,RelWithDebInfo>:SMILE_DIAGNOSTICS=1>
        $<$<NOT:$<CONFIG:Debug,RelWithDebInfo>>:SMILE_DIAGNOSTICS=0>
)

# Bibliotecas necessarias para DirectX 12 + DXGI
target_link_libraries(SmileEngine
    PUBLIC
        d3d12
        dxgi
        dxguid
        windowscodecs
        ole32
    PRIVATE
        omm-lib
        DirectXTex
)

target_include_directories(SmileEngine PRIVATE
    "${SMILE_OMM_ROOT}/libraries/omm-lib/include"
)
target_compile_definitions(SmileEngine PUBLIC SMILE_D3D12_AGILITY_VERSION=619)

# === FSR (AMD FidelityFX Super Resolution — upscaler FSR 3.1 via ffx-api) ========================
# FidelityFX SDK 1.1.4 com a API unificada (ffx-api): linka a import lib do amd_fidelityfx_dx12.dll +
# a DLL fica ao lado do exe (os shaders vem embutidos na DLL). Por ser C-ABI atraves de fronteira de
# DLL, NAO tem conflito de CRT — vale p/ Debug E Release (a integracao anterior era Release-only por causa das
# static libs /MD). Se ausente, FsrPass compila como stub (SMILE_FSR_ENABLED=0) e a engine usa o TAA.
set(SMILE_FSR_ROOT "D:/Engines/FidelityFX-SDK-v1.1.4" CACHE PATH "Raiz do FidelityFX SDK (ffx-api)")
set(_fsr_inc "${SMILE_FSR_ROOT}/ffx-api/include")
set(_fsr_lib "${SMILE_FSR_ROOT}/PrebuiltSignedDLL/amd_fidelityfx_dx12.lib")
set(SMILE_FSR_DLL "${SMILE_FSR_ROOT}/PrebuiltSignedDLL/amd_fidelityfx_dx12.dll"
    CACHE FILEPATH "amd_fidelityfx_dx12.dll p/ copiar ao lado do exe")
if(EXISTS "${_fsr_inc}/ffx_api/ffx_api.h" AND EXISTS "${_fsr_lib}")
    message(STATUS "FSR encontrado: ${SMILE_FSR_ROOT} (ffx-api, Debug+Release)")
    target_include_directories(SmileEngine PRIVATE "${_fsr_inc}")
    target_compile_definitions(SmileEngine PRIVATE SMILE_FSR_ENABLED=1)
    target_link_libraries(SmileEngine PUBLIC "${_fsr_lib}")
else()
    message(WARNING "FSR nao encontrado em ${SMILE_FSR_ROOT} — FsrPass compila como stub")
    target_compile_definitions(SmileEngine PRIVATE SMILE_FSR_ENABLED=0)
endif()

# === Streamline (NVIDIA DLSS Super Resolution — kFeatureDLSS) ====================================
# Manual hooking: linka a import lib sl.interposer + as DLLs (production) ficam ao lado do exe. As
# funcoes core sao extern "C" via DLL, entao vale Debug E Release. Se ausente, DlssPass compila como
# stub (SMILE_SL_ENABLED=0) e o DLSS some do seletor (Available()=false), caindo no FSR/None.
set(SMILE_SL_ROOT "D:/Engines/Streamline-2.14.1" CACHE PATH "Raiz do NVIDIA Streamline SDK")
set(_sl_inc "${SMILE_SL_ROOT}/include")
set(_sl_lib "${SMILE_SL_ROOT}/lib/x64/sl.interposer.lib")
set(_sl_bin "${SMILE_SL_ROOT}/bin/x64")
# DLLs production a copiar ao lado do exe. SR = sl.dlss/nvngx_dlss; RR (Ray Reconstruction) =
# sl.dlss_d/nvngx_dlssd (plugin + modelo neural do denoiser).
set(SMILE_SL_DLLS
    "${_sl_bin}/sl.interposer.dll"
    "${_sl_bin}/sl.common.dll"
    "${_sl_bin}/sl.dlss.dll"
    "${_sl_bin}/nvngx_dlss.dll"
    "${_sl_bin}/sl.dlss_d.dll"
    "${_sl_bin}/nvngx_dlssd.dll"
    CACHE STRING "DLLs do Streamline/DLSS (SR + RR) p/ copiar ao lado do exe")
# Migra caches antigos: set(... CACHE) nao reescreve um cache ja existente, entao um build/ configurado
# antes do RR ficaria sem os 2 DLLs novos. Acrescenta-os (com FORCE) so quando faltarem, preservando
# qualquer customizacao da lista.
foreach(_rr_dll "${_sl_bin}/sl.dlss_d.dll" "${_sl_bin}/nvngx_dlssd.dll")
    if(NOT "${_rr_dll}" IN_LIST SMILE_SL_DLLS)
        list(APPEND SMILE_SL_DLLS "${_rr_dll}")
        set(SMILE_SL_DLLS "${SMILE_SL_DLLS}" CACHE STRING
            "DLLs do Streamline/DLSS (SR + RR) p/ copiar ao lado do exe" FORCE)
    endif()
endforeach()
if(EXISTS "${_sl_inc}/sl.h" AND EXISTS "${_sl_lib}")
    message(STATUS "Streamline/DLSS encontrado: ${SMILE_SL_ROOT}")
    target_include_directories(SmileEngine PRIVATE "${_sl_inc}")
    target_compile_definitions(SmileEngine PRIVATE SMILE_SL_ENABLED=1)
    target_link_libraries(SmileEngine PUBLIC "${_sl_lib}")
else()
    message(WARNING "Streamline nao encontrado em ${SMILE_SL_ROOT} — DlssPass compila como stub")
    target_compile_definitions(SmileEngine PRIVATE SMILE_SL_ENABLED=0)
endif()

# === NRD (NVIDIA Real-time Denoising) — denoiser do ReSTIR GI (RELAX_DIFFUSE) ===================
# Caminho D3D12 DIRETO (sem NRI): linka a import lib + a DLL fica ao lado do exe. NRD usa
# AllocationCallbacks proprios, entao a MESMA DLL Release serve p/ Debug+Release da engine (nao
# tem conflito de CRT como a integracao FSR anterior). Exposto via SMILE_NRD_ROOT. Ver memory/project_restir_gi_roadmap.
set(SMILE_NRD_ROOT "D:/Engines/NRD" CACHE PATH "Raiz do NRD SDK")
set(_nrd_inc "${SMILE_NRD_ROOT}/Include")
set(_nrd_lib "${SMILE_NRD_ROOT}/_Bin/Release/NRD.lib")
set(SMILE_NRD_DLL "${SMILE_NRD_ROOT}/_Bin/Release/NRD.dll" CACHE FILEPATH "NRD.dll p/ copiar ao lado do exe")
if(EXISTS "${_nrd_inc}/NRD.h" AND EXISTS "${_nrd_lib}")
    message(STATUS "NRD encontrado: ${SMILE_NRD_ROOT}")
    target_include_directories(SmileEngine PRIVATE "${_nrd_inc}")
    target_compile_definitions(SmileEngine PUBLIC SMILE_NRD_ENABLED=1)
    target_link_libraries(SmileEngine PUBLIC "${_nrd_lib}")
else()
    message(WARNING "NRD nao encontrado em ${SMILE_NRD_ROOT} — NrdDenoiser compila como stub")
    target_compile_definitions(SmileEngine PUBLIC SMILE_NRD_ENABLED=0)
endif()

# === NVAPI — instrumentacao de timer nos shaders de RT (FShaderTimer) ===========================
# So p/ a extensao HLSL NvGetSpecial (timer global da GPU). A nvapi64.lib e ESTATICA e carrega a
# nvapi64.dll do driver sozinha; em maquina sem driver NVIDIA o NvAPI_Initialize apenas falha e a
# feature se desliga em runtime — nao ha DLL p/ copiar ao lado do exe. Sem o SDK, SMILE_NVAPI_ENABLED=0
# e as permutacoes instrumentadas nem sao compiladas (ver Shaders/CMakeLists.txt).
# Origem: github.com/NVIDIA/nvapi (MIT).
set(SMILE_NVAPI_ROOT "D:/Engines/nvapi" CACHE PATH "Raiz do NVAPI SDK (github.com/NVIDIA/nvapi)")
set(_nvapi_lib "${SMILE_NVAPI_ROOT}/amd64/nvapi64.lib")
if(EXISTS "${SMILE_NVAPI_ROOT}/nvapi.h" AND EXISTS "${_nvapi_lib}")
    message(STATUS "NVAPI encontrado: ${SMILE_NVAPI_ROOT}")
    target_include_directories(SmileEngine PRIVATE "${SMILE_NVAPI_ROOT}")
    target_compile_definitions(SmileEngine PUBLIC SMILE_NVAPI_ENABLED=1)
    target_link_libraries(SmileEngine PUBLIC "${_nvapi_lib}")
else()
    message(STATUS "NVAPI nao encontrado em ${SMILE_NVAPI_ROOT} — timer de shader desligado")
    target_compile_definitions(SmileEngine PUBLIC SMILE_NVAPI_ENABLED=0)
endif()

set_target_properties(SmileEngine PROPERTIES FOLDER "Engine")
set_target_properties(SmileVersionStamp PROPERTIES FOLDER "Engine/Build")
