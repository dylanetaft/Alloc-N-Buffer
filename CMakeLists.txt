cmake_minimum_required(VERSION 3.14)
project(allocnbuffer VERSION 1.0.0 LANGUAGES C)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CMakePackageConfigHelpers)
include(GNUInstallDirs)

file(GLOB_RECURSE SOURCE_FILES ${PROJECT_SOURCE_DIR}/src/*.c)

option(BUILD_TESTS "Build tests" OFF)
option(BUILD_FUZZ "Build fuzz targets (requires clang with libFuzzer)" OFF)

# Linkage follows BUILD_SHARED_LIBS, as with libev. Unset means static.
add_library(allocnbuffer ${SOURCE_FILES})
add_library(allocnbuffer::allocnbuffer ALIAS allocnbuffer)
set_target_properties(allocnbuffer PROPERTIES
  EXPORT_NAME allocnbuffer
)
target_include_directories(allocnbuffer PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

set(ALLOCNBUFFER_CMAKE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/allocnbuffer")
configure_package_config_file(
  "${PROJECT_SOURCE_DIR}/cmake/allocnbufferConfig.cmake.in"
  "${PROJECT_BINARY_DIR}/allocnbufferConfig.cmake"
  INSTALL_DESTINATION "${ALLOCNBUFFER_CMAKE_INSTALL_DIR}"
)
write_basic_package_version_file(
  "${PROJECT_BINARY_DIR}/allocnbufferConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMajorVersion
)

install(TARGETS allocnbuffer
  EXPORT allocnbufferTargets
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/allocnbuffer"
)
install(EXPORT allocnbufferTargets
  FILE allocnbufferTargets.cmake
  NAMESPACE allocnbuffer::
  DESTINATION "${ALLOCNBUFFER_CMAKE_INSTALL_DIR}"
)
install(FILES
  "${PROJECT_BINARY_DIR}/allocnbufferConfig.cmake"
  "${PROJECT_BINARY_DIR}/allocnbufferConfigVersion.cmake"
  DESTINATION "${ALLOCNBUFFER_CMAKE_INSTALL_DIR}"
)

if(BUILD_TESTS)
  enable_testing()

  include(FetchContent)
  FetchContent_Declare(
    unity
    GIT_REPOSITORY https://github.com/ThrowTheSwitch/Unity.git
    GIT_TAG        v2.6.1
  )
  FetchContent_MakeAvailable(unity)

  add_executable(anb_tests tests/test_slab.c tests/test_blob.c)
  target_link_libraries(anb_tests unity allocnbuffer::allocnbuffer)

  add_test(NAME anb_test COMMAND anb_tests)
endif()

if(BUILD_FUZZ)
  add_executable(fuzz_slab fuzz/fuzz_slab.c)
  target_link_libraries(fuzz_slab allocnbuffer::allocnbuffer)
  target_compile_options(fuzz_slab PRIVATE -fsanitize=fuzzer,address,undefined -g -O1)
  target_link_options(fuzz_slab PRIVATE -fsanitize=fuzzer,address,undefined)
endif()
