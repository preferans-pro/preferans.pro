# SPDX-License-Identifier: AGPL-3.0-only
#
# Copyright (c) 2025 Oleksandr Kozlov

cmake_minimum_required(VERSION 3.16.3)
project(server CXX)

option(PREF_STATIC "Link server executables without shared libraries" OFF)
if(PREF_STATIC)
    if(ENABLE_SANITIZERS OR ENABLE_THREAD_SANITIZER)
        message(FATAL_ERROR "PREF_STATIC is incompatible with sanitizers")
    endif()
    # Config packages must themselves export static targets; -static also makes a
    # shared-only imported target fail rather than silently produce a dynamic binary.
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
    set(OPENSSL_USE_STATIC_LIBS TRUE)
    add_link_options(-static)
endif()

list(PREPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/../cmake)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

if(CMAKE_BUILD_TYPE STREQUAL Debug)
    option(ENABLE_SANITIZERS "Enable undefined behavior, leak, and address sanitizers" OFF)
    option(ENABLE_THREAD_SANITIZER "Enable the thread sanitizer" OFF)
endif()

include(build)
include(flags)

if(CMAKE_BUILD_TYPE STREQUAL Debug)
    include(ccache)
    include(clang-format)
    include(clang-tidy)
    include(cmake-format)
    include(sanitizers)
endif()

find_package(Microsoft.GSL REQUIRED)
find_package(SQLiteCpp REQUIRED)
find_package(boost_headers REQUIRED)
find_package(botan REQUIRED)
find_package(date REQUIRED)
find_package(docopt REQUIRED)
find_package(fmt REQUIRED)
find_package(protobuf CONFIG REQUIRED)
find_package(range-v3 REQUIRED)
find_package(spdlog REQUIRED)
find_package(stdexec REQUIRED)

if(PREF_STATIC)
    if(NOT TARGET botan::botan-static)
        message(FATAL_ERROR "PREF_STATIC requires a Botan installation exporting botan::botan-static")
    endif()
    get_target_property(BOTAN_STATIC_ARCHIVE botan::botan-static IMPORTED_LOCATION)
    if(NOT EXISTS "${BOTAN_STATIC_ARCHIVE}")
        message(FATAL_ERROR "PREF_STATIC requires the Botan archive: ${BOTAN_STATIC_ARCHIVE}")
    endif()
    # This application uses stdexec's Asio scheduler, not its TBB backend.
    # Some installed stdexec packages nevertheless export TBB as an
    # unconditional dependency; do not require a shared TBB in this build.
    get_target_property(STDEXEC_LINKS STDEXEC::stdexec INTERFACE_LINK_LIBRARIES)
    if(STDEXEC_LINKS)
        list(REMOVE_ITEM STDEXEC_LINKS TBB::tbb)
        set_property(TARGET STDEXEC::stdexec PROPERTY INTERFACE_LINK_LIBRARIES "${STDEXEC_LINKS}")
    endif()
    add_compile_definitions(_GLIBCXX_USE_TBB_PAR_BACKEND=0)
    set(PREF_BOTAN_TARGET botan::botan-static)
    if(TARGET docopt_s)
        set(PREF_DOCOPT_TARGET docopt_s)
    else()
        set(PREF_DOCOPT_TARGET docopt)
    endif()
else()
    set(PREF_BOTAN_TARGET botan::botan)
    set(PREF_DOCOPT_TARGET docopt)
endif()

if(CMAKE_BUILD_TYPE STREQUAL Debug OR CMAKE_BUILD_TYPE STREQUAL RelWithDebInfo)
    find_package(Catch2 REQUIRED)
endif()
if(PREF_SSL)
    if(PREF_STATIC)
        find_package(OpenSSL CONFIG REQUIRED PATH_SUFFIXES lib64/cmake/OpenSSL)
    else()
        find_package(OpenSSL REQUIRED)
    endif()
    message(STATUS "PREF_SSL: ${PREF_SSL}")
endif()

add_library(proto-objects OBJECT ${PROJECT_SOURCE_DIR}/../proto/pref.proto ${PROJECT_SOURCE_DIR}/../proto/admin.proto)
target_link_libraries(proto-objects PRIVATE protobuf::libprotobuf-lite)
if(ENABLE_SANITIZERS)
    # Protobuf 36 uses a different default-message layout under ASan. Match the generated code and system library
    # in every translation unit that includes protobuf headers.
    add_compile_definitions(PROTOBUF_MESSAGE_GLOBALS_TEMPORARY_OPTOUT)
    # The generated code is built without ASan: with it, the has-bit check of the protobuf headers, which they turn on
    # under ASan, crashes in the system libprotobuf-lite on every message (`TcParser::VerifyHasBitConsistency`).
    target_compile_options(proto-objects PRIVATE -fno-sanitize=address)
endif()
protobuf_generate(
    TARGET
    proto-objects
    IMPORT_DIRS
    ${PROJECT_SOURCE_DIR}/../proto
    PROTOC_OUT_DIR
    ${PROJECT_SOURCE_DIR}/../proto
    LANGUAGE
    cpp
)
# The generated code isn't ours to fix: build it without warnings.
set_source_files_properties(
    ${PROJECT_SOURCE_DIR}/../proto/pref.pb.cc ${PROJECT_SOURCE_DIR}/../proto/admin.pb.cc PROPERTIES COMPILE_OPTIONS -w
)
protobuf_generate(
    TARGET
    proto-objects
    IMPORT_DIRS
    ${PROJECT_SOURCE_DIR}/../proto
    PROTOC_OUT_DIR
    ${PROJECT_SOURCE_DIR}/../tests
    LANGUAGE
    python
)

add_library(
    serverlib STATIC
    src/admin.cpp
    src/main.cpp
    src/pref_cli.cpp
    src/server.cpp
)

target_link_libraries(
    serverlib
    PUBLIC Boost::headers
           Microsoft.GSL::GSL
           ${PREF_BOTAN_TARGET}
           date::date
           date::date-tz
           ${PREF_DOCOPT_TARGET}
           fmt::fmt
           proto-objects
           protobuf::libprotobuf-lite
           range-v3::range-v3
           SQLiteCpp
           STDEXEC::stdexec
)

if(PREF_STATIC)
    target_link_libraries(serverlib PUBLIC spdlog::spdlog_header_only)
endif()

if(PREF_SSL)
    add_compile_definitions("PREF_SSL")
    target_link_libraries(serverlib PUBLIC OpenSSL::SSL)
endif()

target_include_directories(serverlib PUBLIC ${PROJECT_SOURCE_DIR}/..)
target_include_directories(serverlib PUBLIC ${PROJECT_SOURCE_DIR}/src)

# The version of the server, the commit it is built of: written at configure time and again at every build
set(PREF_SERVER_VERSION_ARGS
    -DSOURCE_DIR=${PROJECT_SOURCE_DIR}/..
    -DINPUT=${PROJECT_SOURCE_DIR}/src/version.hpp.in
    -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/server_version.hpp)
execute_process(COMMAND ${CMAKE_COMMAND} ${PREF_SERVER_VERSION_ARGS} -P ${PROJECT_SOURCE_DIR}/../cmake/git_version.cmake)
add_custom_target(server_version
    COMMAND ${CMAKE_COMMAND} ${PREF_SERVER_VERSION_ARGS} -P ${PROJECT_SOURCE_DIR}/../cmake/git_version.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/generated/server_version.hpp
    COMMENT "Checking the version of the server")

add_executable(server src/main.cpp)
target_link_libraries(server serverlib)
# for main.cpp, which is in the library and the server both
target_include_directories(serverlib PUBLIC ${CMAKE_CURRENT_BINARY_DIR}/generated)
add_dependencies(serverlib server_version)

add_executable(pref-cli src/pref_cli.cpp)
target_link_libraries(pref-cli serverlib)

if(CMAKE_BUILD_TYPE STREQUAL Debug OR CMAKE_BUILD_TYPE STREQUAL RelWithDebInfo)
    add_executable(test_server tests/test_admin.cpp tests/test_arena.cpp tests/test_bot.cpp tests/test_deal_storage.cpp tests/test_lobby.cpp tests/test_server.cpp)
    target_link_libraries(test_server PRIVATE Catch2::Catch2WithMain serverlib)
    # The arena's frozen control, a pinned older bot built beside the current one (opt-in, see tests/frozen_bot.cmake)
    include(${PROJECT_SOURCE_DIR}/tests/frozen_bot.cmake)
    if(PREF_ARENA_FROZEN_REV OR PREF_ARENA_FROZEN_DIR)
        pref_add_frozen_bot(test_server)
    endif()
endif()
