cmake_minimum_required(VERSION 3.16)
project(torrent-peer VERSION 0.6.3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

find_package(OpenSSL 3.0 REQUIRED)
find_package(Threads REQUIRED)

option(TP_SANITIZE "Enable ASan/UBSan" OFF)
option(TP_ASSERTIONS "Enable libstdc++ assertions" OFF)
option(TP_BUILD_TESTS "Build unit and regression tests" ON)
option(TP_FUZZ "Build libFuzzer harness (clang only)" OFF)

if(TP_SANITIZE)
    add_compile_options(
            -fsanitize=address,undefined
            -fno-omit-frame-pointer
    )
    add_link_options(-fsanitize=address,undefined)
endif()

if(TP_ASSERTIONS)
    add_compile_options(-D_GLIBCXX_ASSERTIONS)
endif()

add_library(torrent_peer_lib STATIC
        src/cli/args.cpp
        src/metainfo/parser.cpp
        src/metainfo/torrent.cpp
        src/metainfo/magnet.cpp
        src/metainfo/metadata_assembler.cpp
        src/runtime/session.cpp
        src/runtime/ban/ban_manager.cpp
        src/runtime/disk/disk_manager.cpp
        src/runtime/disk/fastresume.cpp
        src/runtime/peer/peer_manager.cpp
        src/runtime/piece/piece_manager.cpp
        src/runtime/tracker/tracker_manager.cpp
        src/runtime/tracker/wire_http.cpp
        src/runtime/tracker/wire_udp.cpp
        src/runtime/peer/inbound.cpp
        src/runtime/peer/outbound.cpp
)
target_compile_definitions(torrent_peer_lib PUBLIC
        TP_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        TP_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        TP_VERSION_PATCH=${PROJECT_VERSION_PATCH}
        TP_VERSION="${PROJECT_VERSION}")

target_include_directories(torrent_peer_lib PUBLIC src)
target_link_libraries(torrent_peer_lib PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
target_compile_options(torrent_peer_lib PRIVATE -Wall -Wextra -Wpedantic)

add_executable(torrent-peer src/main.cpp)
target_link_libraries(torrent-peer PRIVATE torrent_peer_lib)

add_executable(tracker-probe tests/tools/tracker_probe.cpp)
target_link_libraries(tracker-probe PRIVATE torrent_peer_lib)

add_executable(peer-probe tests/tools/peer_probe.cpp)
target_link_libraries(peer-probe PRIVATE torrent_peer_lib)

if(TP_BUILD_TESTS)
    enable_testing()

    add_executable(test-parser tests/test_parser.cpp)
    target_link_libraries(test-parser PRIVATE torrent_peer_lib)
    add_test(NAME parser COMMAND test-parser)

    add_executable(test-disk tests/test_disk.cpp)
    target_link_libraries(test-disk PRIVATE torrent_peer_lib)
    add_test(NAME disk COMMAND test-disk)

    add_executable(test-torrent tests/test_torrent.cpp)
    target_link_libraries(test-torrent PRIVATE torrent_peer_lib OpenSSL::Crypto)
    add_test(NAME torrent COMMAND test-torrent)

    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        foreach(scenario baseline choke disconnect timeout silent bad-data write-flood cancel choking)
            add_test(NAME swarm-${scenario}
                    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/swarm_test.py
                    $<TARGET_FILE:torrent-peer> ${scenario})
            set_tests_properties(swarm-${scenario} PROPERTIES LABELS swarm TIMEOUT 60)
        endforeach()
        # runs on the real 10 s / 30 s choke intervals, about 42 s
        set_tests_properties(swarm-choking PROPERTIES TIMEOUT 90)
    endif()
endif()

if(TP_FUZZ)
    add_executable(fuzz-parser tests/fuzz_parser.cpp src/metainfo/parser.cpp)
    target_include_directories(fuzz-parser PRIVATE src)
    target_compile_options(fuzz-parser PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(fuzz-parser PRIVATE -fsanitize=fuzzer,address,undefined)
endif()
