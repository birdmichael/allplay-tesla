# Shared projection and input types are also used by the protocol core.
target_sources(allplay_core PRIVATE common/location.cpp common/location_link.cpp
    common/iap_projection.cpp common/iap_tunnel.cpp common/route_guidance.cpp
    common/park_classic.cpp common/park_resources.cpp common/park_protocol.cpp common/park_diagnostics.cpp)
target_include_directories(allplay_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/common")
target_link_libraries(allplay_core PRIVATE PkgConfig::OPUS)
add_library(adapter_address STATIC common/adapter_address.c common/car_audio.c common/hotspot.c common/radio_snapshot.c)
target_include_directories(adapter_address PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/common")

add_subdirectory(usb)
add_subdirectory(rootd)
add_subdirectory(btbridge)
add_dependencies(allplay-rootd allplay-usb)
add_subdirectory(receiver)
add_executable(carplay-supervisor supervisor/carplay_supervisor.c)
target_include_directories(carplay-supervisor PRIVATE common)
add_executable(carplay-view ../third_party/qr/qrcodegen.c view/carplay_view.c view/settings.c rootd/rootd_devices.c rootd/rootd_state.c)
target_include_directories(carplay-view PRIVATE common rootd)
set(ALLPLAY_BUILD_NUMBER "" CACHE STRING "GitHub Actions run number")
set(display_version "${PROJECT_VERSION}")
if(ALLPLAY_BUILD_NUMBER MATCHES "^[0-9]+$")
    string(APPEND display_version " (${ALLPLAY_BUILD_NUMBER})")
endif()
target_compile_definitions(carplay-view PRIVATE DEVICES_VIEW_ONLY ALLPLAY_PRESENT_CLOCK
    ALLPLAY_VERSION="${display_version}")
target_link_libraries(carplay-view PRIVATE ${CMAKE_DL_LIBS} adapter_address PkgConfig::XRENDER PkgConfig::XCB PkgConfig::CAIRO)

set(programs allplay-rootd allplay-usb allplay-btbridge carplay-allplay carplay-supervisor carplay-view)
foreach(program IN LISTS programs)
    target_compile_options(${program} PRIVATE -Wall -Wextra)
endforeach()
# The default backend and the system launcher are a matched build. The
# UI-only component must never replace either half of that pair.
install(TARGETS carplay-supervisor carplay-allplay carplay-view
        RUNTIME DESTINATION bin COMPONENT BmCarplayUpdate)
install(TARGETS allplay-rootd allplay-usb allplay-btbridge RUNTIME DESTINATION bin)
install(FILES "${PROJECT_SOURCE_DIR}/third_party/qr/LICENSE" DESTINATION licenses
        RENAME qrcodegen.txt COMPONENT BmCarplayUpdate)

if(ALLPLAY_BUILD_PLUGIN)
    add_subdirectory(plugin)
endif()
