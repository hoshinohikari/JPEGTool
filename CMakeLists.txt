cmake_minimum_required(VERSION 3.21)

project(JPEGTool VERSION 1.1.0 LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "JPEGTool currently supports Windows x64 with MSVC only.")
endif()

option(JPEGTOOL_BUILD_TESTS "Build the GoogleTest and CLI smoke tests" OFF)

find_package(JPEG REQUIRED)
find_package(Eigen3 CONFIG REQUIRED)
find_package(lcms2 CONFIG REQUIRED)
find_package(pugixml CONFIG REQUIRED)
find_package(OpenMP REQUIRED COMPONENTS CXX)

find_package(argparse CONFIG REQUIRED)
find_package(glaze CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

add_library(jpegtool_core STATIC
  src/core/build_config.cpp
  src/core/version.cpp
  src/jpeg/jpeg_reader.cpp
)
add_library(JPEGTool::core ALIAS jpegtool_core)

target_include_directories(jpegtool_core
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
)
target_compile_features(jpegtool_core PUBLIC cxx_std_23)
target_compile_definitions(jpegtool_core
  PUBLIC JPEGTOOL_VERSION="${PROJECT_VERSION}"
)
target_compile_options(jpegtool_core
  PRIVATE
    /arch:AVX2
    /W4
    /permissive-
)
target_link_libraries(jpegtool_core
  PUBLIC
    JPEG::JPEG
    Eigen3::Eigen
    lcms2::lcms2
    pugixml::pugixml
    OpenMP::OpenMP_CXX
)

target_sources(jpegtool_core PRIVATE
  src/jpeg/coefficient_compare.cpp
)

target_sources(jpegtool_core PRIVATE
  src/jpeg/quality_analysis.cpp
)

target_sources(jpegtool_core PRIVATE
  src/jpeg/orientation_transform.cpp
)

add_executable(jpegtool
  src/cli/main.cpp
)
target_compile_features(jpegtool PRIVATE cxx_std_23)
target_link_libraries(jpegtool
  PRIVATE
    JPEGTool::core
    argparse::argparse
    glaze::glaze
    spdlog::spdlog
)

target_sources(jpegtool_core PRIVATE
  src/core/memory_budget.cpp
)

target_sources(jpegtool_core PRIVATE
  src/jpeg/jpeg_writer.cpp
)

target_sources(jpegtool_core PRIVATE
  src/jpeg/metadata.cpp
)

target_sources(jpegtool_core PRIVATE
  src/jpeg/publish.cpp
)

target_sources(jpegtool_core PRIVATE
  src/chroma/chroma.cpp
)

target_sources(jpegtool_core PRIVATE
  src/chroma/candidate_search.cpp
)

target_sources(jpegtool_core PRIVATE
  src/chroma/auto_chroma.cpp
)

if(JPEGTOOL_BUILD_TESTS)
  enable_testing()

  target_compile_definitions(jpegtool_core PUBLIC JPEGTOOL_ENABLE_TEST_SEAMS)

  find_package(GTest CONFIG REQUIRED)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  find_program(JPEGTOOL_CJPEG_EXECUTABLE
    NAMES cjpeg cjpeg.exe
    HINTS
      "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/tools/libjpeg-turbo"
      "${CMAKE_BINARY_DIR}/vcpkg_installed/${VCPKG_TARGET_TRIPLET}/tools/libjpeg-turbo"
    REQUIRED
  )

  add_executable(jpegtool_core_tests
    tests/core/version_test.cpp
    tests/core/jpeg_reader_test.cpp
  )
  target_link_libraries(jpegtool_core_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )

  add_executable(jpegtool_ticket15_exhaustive
    tools/ticket15_exhaustive.cpp
  )
  target_compile_features(jpegtool_ticket15_exhaustive PRIVATE cxx_std_23)
  target_link_libraries(jpegtool_ticket15_exhaustive PRIVATE JPEGTool::core)

  add_executable(jpegtool_coefficient_compare_tests
    tests/core/coefficient_compare_test.cpp
  )
  target_link_libraries(jpegtool_coefficient_compare_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )

  add_executable(jpegtool_orientation_transform_tests
    tests/core/orientation_transform_test.cpp
  )
  target_link_libraries(jpegtool_orientation_transform_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )

  include(GoogleTest)
  gtest_discover_tests(jpegtool_coefficient_compare_tests)
  gtest_discover_tests(jpegtool_orientation_transform_tests)
  gtest_discover_tests(jpegtool_core_tests)

  add_test(
    NAME jpegtool_cli_smoke
    COMMAND
      "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_smoke.py"
      "$<TARGET_FILE:jpegtool>"
      "${JPEGTOOL_CJPEG_EXECUTABLE}"
  )

  add_test(
    NAME jpegtool_batch_smoke
    COMMAND
      "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/batch_smoke.py"
      "$<TARGET_FILE:jpegtool>"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/samples/local/_DSC5247.jpg"
  )

  add_executable(jpegtool_memory_budget_tests
    tests/core/memory_budget_test.cpp
  )
  target_link_libraries(jpegtool_memory_budget_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )
  gtest_discover_tests(jpegtool_memory_budget_tests)

  add_executable(jpegtool_jpeg_writer_tests
    tests/core/jpeg_writer_test.cpp
  )
  target_link_libraries(jpegtool_jpeg_writer_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )
  gtest_discover_tests(jpegtool_jpeg_writer_tests)

  add_executable(jpegtool_metadata_tests
    tests/core/metadata_test.cpp
  )
  target_link_libraries(jpegtool_metadata_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )
  gtest_discover_tests(jpegtool_metadata_tests)

  add_executable(jpegtool_publish_tests
    tests/core/publish_test.cpp
  )
  target_link_libraries(jpegtool_publish_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )
  gtest_discover_tests(jpegtool_publish_tests)

  add_executable(jpegtool_chroma_tests
    tests/core/chroma_test.cpp
  )
  target_link_libraries(jpegtool_chroma_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )
  gtest_discover_tests(jpegtool_chroma_tests)

  add_executable(jpegtool_candidate_search_tests
    tests/core/candidate_search_test.cpp
  )
  target_link_libraries(jpegtool_candidate_search_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )
  gtest_discover_tests(jpegtool_candidate_search_tests)

  add_executable(jpegtool_auto_chroma_tests
    tests/core/auto_chroma_test.cpp
  )
  target_link_libraries(jpegtool_auto_chroma_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )
  gtest_discover_tests(jpegtool_auto_chroma_tests)

  add_executable(jpegtool_quality_analysis_tests
    tests/core/quality_analysis_test.cpp
  )
  target_link_libraries(jpegtool_quality_analysis_tests
    PRIVATE
      JPEGTool::core
      GTest::gtest_main
  )
  gtest_discover_tests(jpegtool_quality_analysis_tests)
endif()
