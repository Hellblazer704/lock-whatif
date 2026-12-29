cmake_minimum_required(VERSION 3.20)
project(lock-whatif VERSION 0.1.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "lock-whatif needs Linux with glibc")
endif()
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
find_package(Threads REQUIRED)
include(GNUInstallDirs)

add_compile_options(-Wall -Wextra -Wshadow)
option(LOCK_WHATIF_WERROR "Treat warnings as errors" OFF)
if(LOCK_WHATIF_WERROR)
  add_compile_options(-Werror)
endif()

add_library(lockwhatif_analyzer STATIC
  src/analyzer/trace.cpp src/analyzer/simulator.cpp src/analyzer/whatif.cpp
  src/analyzer/symbols.cpp src/analyzer/html.cpp)

# libstdc++ is linked statically so the shim adds no C++ runtime to C programs.
add_library(lockwhatif SHARED src/shim/shim.cpp)
target_compile_options(lockwhatif PRIVATE -fvisibility=hidden -fno-exceptions -fno-rtti)
target_link_options(lockwhatif PRIVATE -static-libstdc++ -static-libgcc)
target_link_libraries(lockwhatif PRIVATE ${CMAKE_DL_LIBS})

add_executable(lock-whatif src/cli/main.cpp src/cli/report.cpp src/cli/validate.cpp)
target_compile_definitions(lock-whatif PRIVATE LOCK_WHATIF_VERSION="${PROJECT_VERSION}")
target_link_libraries(lock-whatif PRIVATE lockwhatif_analyzer Threads::Threads)

add_executable(lwi-workloads bench/workloads.cpp)
target_link_libraries(lwi-workloads PRIVATE Threads::Threads)

install(TARGETS lock-whatif lwi-workloads RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS lockwhatif LIBRARY DESTINATION lib/lock-whatif)
