add_executable(allplay-btbridge allplay_btbridge.cpp bsa_client.cpp log.cpp)
target_include_directories(allplay-btbridge PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(allplay-btbridge PRIVATE PkgConfig::DBUS Threads::Threads ${CMAKE_DL_LIBS})
