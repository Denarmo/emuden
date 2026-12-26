# Native EmuDEN Streaming & LAN ROM Host Service (cross-platform core + Windows host executable)

if(WIN32)
    den_module(host
        DEPS den_base den_platform den_net den_streaming den_library den_store
        PRIVATE_DEPS opus d3d11 d3dcompiler dxgi gdi32 mf mfplat mfuuid mfreadwrite evr avrt mmdevapi winmm
                     ws2_32 iphlpapi secur32 crypt32 ncrypt wtsapi32 userenv advapi32
                     shell32 ole32 oleaut32 uuid user32 shlwapi setupapi)
    target_compile_definitions(den_host PUBLIC
        DEN_HAS_WINDOWS_HOST=1
        DEN_HOST_VERSION="${PROJECT_VERSION}"
        DEN_HOST_PROTOCOL_VERSION=1)
    target_include_directories(den_host PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvenc")
    if(DEN_BUILD_TESTS AND TARGET den_host_tests)
        target_include_directories(den_host_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(den_host_tests PRIVATE
            opus d3d11 d3dcompiler dxgi gdi32 mf mfplat mfuuid mfreadwrite evr avrt mmdevapi winmm
            ws2_32 iphlpapi secur32 crypt32 ncrypt wtsapi32 userenv advapi32
            shell32 ole32 oleaut32 uuid user32 shlwapi setupapi)
    endif()

    add_executable(emuden-host "${CMAKE_CURRENT_SOURCE_DIR}/cli/main.cpp")
    target_link_libraries(emuden-host PRIVATE den_host)
    den_warnings(emuden-host)
else()
    den_module(host
        DEPS den_base den_platform den_net den_streaming den_library den_store
        EXCLUDE ".*_win\\.cpp$" ".*host_server\\.cpp$")
endif()
