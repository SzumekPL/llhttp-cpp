cmake_minimum_required(VERSION 3.24)
project(llhttp_cpp LANGUAGES C CXX)

include(FetchContent)
FetchContent_Declare(llhttp
    GIT_REPOSITORY https://github.com/nodejs/llhttp.git
    GIT_TAG        release/v9.5.0 # .github/upstream-check.sh reads and bumps this line; only release/ tags hold the C files
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none # not its CMake project: it sets CMAKE_BUILD_TYPE for everyone and installs its own files
)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(llhttp tl_expected span_lite)

include(GNUInstallDirs)
# Upstream's list without llhttp_sse42.c, a second copy of the parser for GCC and Clang on x86-64: this way every
# compiler runs the same parser. api.c supports a build without it.
add_library(llhttp_static STATIC
    ${llhttp_SOURCE_DIR}/src/llhttp.c ${llhttp_SOURCE_DIR}/src/http.c ${llhttp_SOURCE_DIR}/src/api.c)
target_include_directories(llhttp_static PUBLIC
    $<BUILD_INTERFACE:${llhttp_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/llhttp_cpp>)

add_library(llhttp_cpp INTERFACE)
add_library(llhttp_cpp::llhttp_cpp ALIAS llhttp_cpp) # same name as after find_package
target_include_directories(llhttp_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # llhttp_cpp/ first: our llhttp.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/llhttp_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(llhttp_cpp INTERFACE llhttp_static)
target_compile_features(llhttp_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(llhttp_cpp CONFIG) + llhttp_cpp::llhttp_cpp.
install(FILES include/llhttp.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# llhttp.h, the library and the stand-ins in subdirectories, so they never overwrite another
# package's copy of the same files (a system llhttp installs llhttp.h and libllhttp.a too).
install(FILES ${llhttp_SOURCE_DIR}/include/llhttp.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/llhttp_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/llhttp_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/llhttp_cpp/nonstd)
install(TARGETS llhttp_cpp llhttp_static EXPORT llhttp_cpp-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/llhttp_cpp)
install(EXPORT llhttp_cpp-targets NAMESPACE llhttp_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/llhttp_cpp)
install(FILES cmake/llhttp_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/llhttp_cpp)

enable_testing()
add_executable(llhttp_test test/llhttp_test.cpp)
target_link_libraries(llhttp_test PRIVATE llhttp_cpp)
add_test(NAME llhttp_test COMMAND llhttp_test)
