cmake_minimum_required(VERSION 3.20)
project(tegra_vaapi LANGUAGES C CXX)

include(CTest)

add_library(tegra_transport STATIC src/drm.cpp)
target_include_directories(tegra_transport PUBLIC src)
target_compile_features(tegra_transport PUBLIC cxx_std_17)
target_compile_options(tegra_transport PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(tegra_transport PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_executable(tegra-probe tools/probe.cpp)
target_link_libraries(tegra-probe PRIVATE tegra_transport)

if(BUILD_TESTING)
  add_executable(tegra-transport-test tests/drm.cpp)
  target_link_libraries(tegra-transport-test PRIVATE tegra_transport)
  add_test(NAME tegra-transport COMMAND tegra-transport-test)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(Threads REQUIRED)
  add_library(tegra-drm-observe MODULE tools/drm-observe.c)
  target_compile_features(tegra-drm-observe PRIVATE c_std_17)
  target_link_libraries(tegra-drm-observe PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
endif()
