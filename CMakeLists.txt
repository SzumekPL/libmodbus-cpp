cmake_minimum_required(VERSION 3.24)
project(libmodbus_cpp LANGUAGES C CXX)

include(FetchContent)
FetchContent_Declare(libmodbus
    GIT_REPOSITORY https://github.com/stephane/libmodbus.git
    GIT_TAG        v3.2.0 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(libmodbus) # upstream has only autotools: this just downloads the sources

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
FetchContent_MakeAvailable(tl_expected span_lite)

include(GNUInstallDirs)

# config.h: the checks from upstream's configure.ac whose results the sources use.
include(CheckIncludeFile)
include(CheckStructHasMember)
include(CheckSymbolExists)
set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
check_symbol_exists(accept4 sys/socket.h HAVE_ACCEPT4)
check_symbol_exists(gai_strerror netdb.h HAVE_GAI_STRERROR)
check_symbol_exists(strlcpy string.h HAVE_STRLCPY)
check_symbol_exists(TIOCM_RTS sys/ioctl.h HAVE_DECL_TIOCM_RTS)
check_symbol_exists(TIOCSRS485 sys/ioctl.h HAVE_DECL_TIOCSRS485)
check_include_file(netinet/in.h HAVE_NETINET_IN_H)
check_include_file(netinet/ip.h HAVE_NETINET_IP_H)
check_struct_has_member("struct termios2" c_ospeed asm/termbits.h HAVE_STRUCT_TERMIOS2)
unset(CMAKE_REQUIRED_DEFINITIONS)
set(modbus_generated ${CMAKE_CURRENT_BINARY_DIR}/generated)
configure_file(cmake/config.h.in ${modbus_generated}/private/config.h)

# modbus-version.h: the version comes from configure.ac, so bumping GIT_TAG is enough.
file(READ ${libmodbus_SOURCE_DIR}/configure.ac configure_ac)
foreach(part MAJOR MINOR MICRO)
    string(TOLOWER ${part} name)
    if(NOT configure_ac MATCHES "libmodbus_version_${name}\\], \\[([0-9]+)\\]")
        message(FATAL_ERROR "no libmodbus_version_${name} in libmodbus's configure.ac")
    endif()
    set(LIBMODBUS_VERSION_${part} ${CMAKE_MATCH_1})
endforeach()
set(LIBMODBUS_VERSION ${LIBMODBUS_VERSION_MAJOR}.${LIBMODBUS_VERSION_MINOR}.${LIBMODBUS_VERSION_MICRO})
configure_file(${libmodbus_SOURCE_DIR}/src/modbus-version.h.in ${modbus_generated}/include/modbus-version.h @ONLY)

# The sources from upstream's src/Makefile.am, built statically.
add_library(modbus STATIC)
target_sources(modbus PRIVATE
    ${libmodbus_SOURCE_DIR}/src/modbus.c ${libmodbus_SOURCE_DIR}/src/modbus-data.c
    ${libmodbus_SOURCE_DIR}/src/modbus-rtu.c ${libmodbus_SOURCE_DIR}/src/modbus-tcp.c)
target_include_directories(modbus
    PUBLIC
        $<BUILD_INTERFACE:${libmodbus_SOURCE_DIR}/src>
        $<BUILD_INTERFACE:${modbus_generated}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/libmodbus_cpp>
    PRIVATE ${modbus_generated}/private)
if(MSVC)
    target_compile_options(modbus PRIVATE "/FI${modbus_generated}/private/config.h")
    # Without DLLBUILD modbus.h declares every function dllimport, which cannot link with a static library.
    target_compile_definitions(modbus PUBLIC DLLBUILD PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(modbus PRIVATE "SHELL:-include \"${modbus_generated}/private/config.h\"")
endif()
if(WIN32)
    target_link_libraries(modbus PUBLIC ws2_32)
endif()

add_library(libmodbus_cpp INTERFACE)
add_library(libmodbus_cpp::libmodbus_cpp ALIAS libmodbus_cpp) # same name as after find_package
target_include_directories(libmodbus_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # libmodbus_cpp/ first: our modbus.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/libmodbus_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(libmodbus_cpp INTERFACE modbus)
target_compile_features(libmodbus_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(libmodbus_cpp CONFIG) + libmodbus_cpp::libmodbus_cpp.
install(FILES include/modbus.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# libmodbus's headers, its library and the stand-ins in subdirectories, so they never overwrite another
# package's copy of the same files (a system libmodbus installs modbus/modbus.h and libmodbus too).
install(FILES ${libmodbus_SOURCE_DIR}/src/modbus.h ${libmodbus_SOURCE_DIR}/src/modbus-rtu.h
    ${libmodbus_SOURCE_DIR}/src/modbus-tcp.h ${modbus_generated}/include/modbus-version.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libmodbus_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libmodbus_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libmodbus_cpp/nonstd)
install(FILES ${libmodbus_SOURCE_DIR}/COPYING.LESSER DESTINATION ${CMAKE_INSTALL_DOCDIR}) # LGPL: it goes with every copy
install(TARGETS libmodbus_cpp modbus EXPORT libmodbus_cpp-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/libmodbus_cpp)
install(EXPORT libmodbus_cpp-targets NAMESPACE libmodbus_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libmodbus_cpp)
install(FILES cmake/libmodbus_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libmodbus_cpp)

enable_testing()
find_package(Threads REQUIRED)
add_executable(modbus_test test/modbus_test.cpp)
target_link_libraries(modbus_test PRIVATE libmodbus_cpp Threads::Threads)
if(WIN32)
    target_sources(modbus_test PRIVATE test/rtu_pipe.c)
    target_include_directories(modbus_test PRIVATE ${modbus_generated}/private)
    foreach(variant windows_h_first windows_h_first_without_winsock)
        add_library(${variant} OBJECT test/windows_h_first.cpp)
        target_link_libraries(${variant} PRIVATE libmodbus_cpp)
    endforeach()
    target_compile_definitions(windows_h_first_without_winsock PRIVATE _WINSOCKAPI_=)
endif()
add_test(NAME modbus_test COMMAND modbus_test)
set_tests_properties(modbus_test PROPERTIES TIMEOUT 300) # a broken wrapper could wait for a frame forever
