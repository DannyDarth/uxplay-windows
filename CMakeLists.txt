cmake_minimum_required(VERSION 3.16)
project(AirPlayGUI LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

# VERSION is the single source of the app, installer and release version.
file(STRINGS "${CMAKE_SOURCE_DIR}/VERSION" APP_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/VERSION")
set(UPDATE_REPOSITORY "DannyDarth/uxplay-windows" CACHE STRING
    "GitHub repository whose releases the app updates from")

find_package(Qt6 COMPONENTS Core Network Widgets REQUIRED)

# build uxplay as a static library
add_subdirectory(libuxplay)

# the WIN32 flag here tells Windows this is a GUI app, not a Console app
add_executable(uxplay-windows WIN32
    src/main.cpp
    src/mainwindow.cpp
    src/airplayworker.cpp
    src/sessionlog.cpp
    src/logviewer.cpp
    src/mdns_responder.cpp
    src/updater.cpp
    src/resources.rc
)

target_link_libraries(uxplay-windows PRIVATE
    Qt6::Core
    Qt6::Network
    Qt6::Widgets
    uxplay
    dwmapi
    winmm
)

target_compile_definitions(uxplay-windows PRIVATE
    APP_VERSION="${APP_VERSION}"
    UPDATE_REPOSITORY="${UPDATE_REPOSITORY}"
)

target_include_directories(uxplay-windows PRIVATE
    ${CMAKE_SOURCE_DIR}/libuxplay
)
