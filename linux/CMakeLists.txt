cmake_minimum_required(VERSION 3.13)
project(marstop CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# No libraries: Bluetooth goes through BlueZ on the system D-Bus, spoken directly.
add_executable(marstop src/main.cpp src/model.cpp src/ble.cpp src/wifi.cpp src/dbus.cpp)
target_compile_options(marstop PRIVATE -Wall -Wextra -O2)
find_package(Threads REQUIRED)
target_link_libraries(marstop PRIVATE Threads::Threads)

install(TARGETS marstop DESTINATION bin)
