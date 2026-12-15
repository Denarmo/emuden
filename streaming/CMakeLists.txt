den_module(streaming DEPS den_base den_platform den_net PRIVATE_DEPS SDL3::SDL3-static)

if(NOT ANDROID)
    add_executable(emuden-artemis "${CMAKE_CURRENT_SOURCE_DIR}/cli/artemis_main.cpp")
    target_link_libraries(emuden-artemis PRIVATE den_streaming den_net den_platform den_base)
    den_warnings(emuden-artemis)
endif()
