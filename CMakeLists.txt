cmake_minimum_required(VERSION 3.16)
project(LimitOrderBook VERSION 3.0.0 LANGUAGES CXX)

# ─── Options ─────────────────────────────────────────────────────────────────
set(LOB_TOP_LEVEL OFF)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(LOB_TOP_LEVEL ON)
endif()

option(LOB_BUILD_TESTS           "Build the test suite"                       ${LOB_TOP_LEVEL})
option(LOB_BUILD_BENCHMARKS      "Build the benchmark harness"                ${LOB_TOP_LEVEL})
option(LOB_BUILD_APPS            "Build the lob_main replay tool"             ${LOB_TOP_LEVEL})
option(LOB_INSTALL               "Generate install rules and the lob package" ${LOB_TOP_LEVEL})
option(LOB_ENABLE_SANITIZERS     "Instrument with AddressSanitizer + UBSan"   OFF)
option(LOB_ENABLE_TSAN           "Instrument with ThreadSanitizer"            OFF)
option(LOB_ENABLE_LTO            "Enable link-time optimisation"              OFF)
option(LOB_ENABLE_NATIVE         "Tune for the build machine (-march=native)" OFF)
option(LOB_WARNINGS_AS_ERRORS    "Treat compiler warnings as errors"          OFF)
option(LOB_BUILD_FUZZERS         "Build libFuzzer targets (needs Clang)"      OFF)
option(LOB_ENABLE_COVERAGE       "Source-based code coverage (needs Clang)"   OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ─── Shared compile settings (interface target) ──────────────────────────────
add_library(lob_options INTERFACE)
target_compile_features(lob_options INTERFACE cxx_std_17)

if(MSVC)
    # C4324: padding added by alignas (OrderNode is cache-line aligned on purpose)
    target_compile_options(lob_options INTERFACE /W4 /permissive- /utf-8 /Zc:__cplusplus /wd4324)
    target_compile_definitions(lob_options INTERFACE _CRT_SECURE_NO_WARNINGS)
    if(LOB_WARNINGS_AS_ERRORS)
        target_compile_options(lob_options INTERFACE /WX)
    endif()
else()
    target_compile_options(lob_options INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
        -Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual -Wnull-dereference)
    if(LOB_WARNINGS_AS_ERRORS)
        target_compile_options(lob_options INTERFACE -Werror)
    endif()
    if(LOB_ENABLE_SANITIZERS)
        target_compile_options(lob_options INTERFACE
            -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
        target_link_options(lob_options INTERFACE -fsanitize=address,undefined)
    endif()
    if(LOB_ENABLE_TSAN)
        if(LOB_ENABLE_SANITIZERS)
            message(FATAL_ERROR "LOB_ENABLE_TSAN cannot be combined with LOB_ENABLE_SANITIZERS")
        endif()
        target_compile_options(lob_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(lob_options INTERFACE -fsanitize=thread)
    endif()
    if(LOB_ENABLE_COVERAGE)
        if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            message(FATAL_ERROR "LOB_ENABLE_COVERAGE needs Clang (llvm-cov)")
        endif()
        target_compile_options(lob_options INTERFACE -fprofile-instr-generate -fcoverage-mapping)
        target_link_options(lob_options INTERFACE -fprofile-instr-generate)
    endif()
    if(LOB_ENABLE_NATIVE)
        include(CheckCXXCompilerFlag)
        check_cxx_compiler_flag(-march=native LOB_HAS_MARCH_NATIVE)
        check_cxx_compiler_flag(-mcpu=native LOB_HAS_MCPU_NATIVE)
        if(LOB_HAS_MARCH_NATIVE)
            target_compile_options(lob_options INTERFACE -march=native)
        elseif(LOB_HAS_MCPU_NATIVE)
            target_compile_options(lob_options INTERFACE -mcpu=native)
        endif()
    endif()
endif()

if(LOB_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT LOB_IPO_OK OUTPUT LOB_IPO_MSG)
    if(LOB_IPO_OK)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(WARNING "LTO requested but not supported: ${LOB_IPO_MSG}")
    endif()
endif()

find_package(Threads REQUIRED)

# ─── Core library ────────────────────────────────────────────────────────────
add_library(lob_core STATIC
    src/Types.cpp
    src/OrderBook.cpp
    src/MatchingEngine.cpp
    src/MessageParser.cpp
    src/MarketDataPublisher.cpp
    src/Threading.cpp
    src/Pipeline.cpp
    src/Crc32c.cpp
    src/Journal.cpp
    src/Snapshot.cpp
    src/Sha256.cpp
    src/net/Auth.cpp   # portable part of the network layer: users and logon checks
)
add_library(lob::core ALIAS lob_core)
include(GNUInstallDirs)
target_include_directories(lob_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(lob_core PUBLIC cxx_std_17)
# lob_options (warnings, sanitizers, coverage) reaches everything built here
# that links lob_core, but is not part of the installed package's interface.
target_link_libraries(lob_core PUBLIC $<BUILD_INTERFACE:lob_options> Threads::Threads)
set_target_properties(lob_core PROPERTIES EXPORT_NAME core)

# ─── Network gateway (POSIX sockets) ─────────────────────────────────────────
set(LOB_HAS_NET OFF)
if(UNIX)
    set(LOB_HAS_NET ON)
    add_library(lob_net STATIC
        src/net/Socket.cpp
        src/net/Gateway.cpp
        src/net/Client.cpp
    )
    add_library(lob::net ALIAS lob_net)
    target_link_libraries(lob_net PUBLIC lob_core)
    set_target_properties(lob_net PROPERTIES EXPORT_NAME net)
endif()

# ─── Replay tool ─────────────────────────────────────────────────────────────
if(LOB_BUILD_APPS)
    add_executable(lob_main src/main.cpp)
    target_link_libraries(lob_main PRIVATE lob_core)
    if(LOB_HAS_NET)
        add_executable(lob_gateway apps/gateway_main.cpp)
        target_link_libraries(lob_gateway PRIVATE lob_net)
    endif()
endif()

# ─── Install and package ─────────────────────────────────────────────────────
# find_package(lob) then provides lob::core and, on POSIX systems, lob::net.
if(LOB_INSTALL)
    include(CMakePackageConfigHelpers)
    set(LOB_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/lob)
    set(lob_libraries lob_core)
    if(LOB_HAS_NET)
        list(APPEND lob_libraries lob_net)
    endif()
    install(TARGETS ${lob_libraries} EXPORT lobTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/lob DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    if(LOB_BUILD_APPS)
        install(TARGETS lob_main RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        if(LOB_HAS_NET)
            install(TARGETS lob_gateway RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        endif()
    endif()
    install(EXPORT lobTargets NAMESPACE lob:: FILE lobTargets.cmake DESTINATION ${LOB_CMAKE_DIR})
    configure_package_config_file(cmake/lobConfig.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/lobConfig.cmake
                                  INSTALL_DESTINATION ${LOB_CMAKE_DIR})
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/lobConfigVersion.cmake
                                     VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/lobConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/lobConfigVersion.cmake
            DESTINATION ${LOB_CMAKE_DIR})
endif()

# ─── Benchmark ───────────────────────────────────────────────────────────────
if(LOB_BUILD_BENCHMARKS)
    add_executable(lob_bench benchmark/benchmark.cpp)
    target_link_libraries(lob_bench PRIVATE lob_core)
    add_executable(lob_pipeline_bench benchmark/pipeline_bench.cpp)
    target_link_libraries(lob_pipeline_bench PRIVATE lob_core)
    if(LOB_HAS_NET)
        add_executable(lob_gateway_bench benchmark/gateway_bench.cpp)
        target_link_libraries(lob_gateway_bench PRIVATE lob_net)
    endif()
endif()

# ─── Fuzzers ─────────────────────────────────────────────────────────────────
# libFuzzer targets, instrumented with ASan + UBSan.  See fuzz/protocol_fuzzer.cpp.
if(LOB_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "LOB_BUILD_FUZZERS needs Clang (libFuzzer)")
    endif()
    add_executable(lob_protocol_fuzzer fuzz/protocol_fuzzer.cpp)
    target_link_libraries(lob_protocol_fuzzer PRIVATE lob_core)
    target_compile_options(lob_protocol_fuzzer PRIVATE
        -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(lob_protocol_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
endif()

# ─── Tests ───────────────────────────────────────────────────────────────────
if(LOB_BUILD_TESTS)
    enable_testing()

    add_executable(lob_tests
        tests/main.cpp
        tests/test_order_book.cpp
        tests/test_stops.cpp
        tests/test_parser.cpp
        tests/test_engine.cpp
        tests/test_stp_iceberg.cpp
        tests/test_market_rules.cpp
        tests/test_pipeline.cpp
        tests/test_journal.cpp
        tests/test_fuzz.cpp
        tests/test_auth.cpp
        tests/test_session_controls.cpp
        tests/test_protocol_fuzz.cpp
    )
    target_compile_definitions(lob_tests PRIVATE
        LOB_FUZZ_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus")
    if(LOB_HAS_NET)
        target_sources(lob_tests PRIVATE tests/test_gateway.cpp)
        target_link_libraries(lob_tests PRIVATE lob_net)   # brings lob_core
    else()
        target_link_libraries(lob_tests PRIVATE lob_core)
    endif()

    add_test(NAME unit_tests COMMAND lob_tests)

    if(LOB_BUILD_APPS)
        add_test(NAME golden_replay
            COMMAND ${CMAKE_COMMAND}
                -DLOB_MAIN=$<TARGET_FILE:lob_main>
                -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/data/sample_orders.csv
                -DEXPECTED_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/golden
                -DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/golden_out
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/GoldenTest.cmake)
    endif()

    # lob_gateway's command line: malformed options print the usage text
    # (nothing starts on a typo), --hash-token prints the digest the users
    # file expects, and start-up errors are reported, not thrown.
    if(LOB_BUILD_APPS AND LOB_HAS_NET)
        set(lob_bad_gateway_args   # one case per entry, its arguments separated by |
            "--port|abc" "--port|70000" "--port|9000x" "--md|127.0.0.1:0" "--md|:30001"
            "--md-ttl|300" "--logon-timeout|-5" "--rate" "--rate|1e3" "--max-order-qty|-1"
            "--max-notional|12.345" "--max-open-orders|4294967296" "--no-such-option")
        set(i 0)
        foreach(case IN LISTS lob_bad_gateway_args)
            math(EXPR i "${i} + 1")
            string(REPLACE "|" ";" args "${case}")
            add_test(NAME gateway_cli_rejects_${i} COMMAND lob_gateway ${args})
            # TIMEOUT: an accepted typo would start a gateway that never exits.
            set_tests_properties(gateway_cli_rejects_${i} PROPERTIES PASS_REGULAR_EXPRESSION "usage: " TIMEOUT 10)
        endforeach()
        add_test(NAME gateway_cli_hash_token
                 COMMAND sh -c "printf 'secret-token\\n' | \"$1\" --hash-token" sh $<TARGET_FILE:lob_gateway>)
        set_tests_properties(gateway_cli_hash_token PROPERTIES
            PASS_REGULAR_EXPRESSION "^930bbdc51b6aed5c2a5678fd6e28dee7a05e8a4b643cfc0b4427c3efb86c0d94\n$")
        add_test(NAME gateway_cli_hash_token_rejects_spaces
                 COMMAND sh -c "printf 'two words\\n' | \"$1\" --hash-token" sh $<TARGET_FILE:lob_gateway>)
        set_tests_properties(gateway_cli_hash_token_rejects_spaces PROPERTIES WILL_FAIL TRUE)
        # --port 0: an ephemeral port, so the test does not depend on 9000 being free.
        add_test(NAME gateway_cli_reports_startup_errors
                 COMMAND lob_gateway --port 0 --users ${CMAKE_CURRENT_BINARY_DIR}/no-such-users-file)
        set_tests_properties(gateway_cli_reports_startup_errors PROPERTIES
            PASS_REGULAR_EXPRESSION "lob_gateway: cannot read users file" TIMEOUT 10)

        # The Python client against the gateway binary (and the client's own
        # codec tests, including conformance with the C++ encoder).
        find_package(Python3 3.8 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME python_client
                     COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests -t . -v
                     WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/python)
            set_tests_properties(python_client PROPERTIES TIMEOUT 300 ENVIRONMENT
                "LOB_GATEWAY=$<TARGET_FILE:lob_gateway>;LOB_FUZZ_CORPUS=${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/protocol;PYTHONDONTWRITEBYTECODE=1")
        endif()
    endif()

    if(LOB_BUILD_BENCHMARKS)
        add_test(NAME bench_smoke COMMAND lob_bench --events 50000 --repeat 1)
        add_test(NAME pipeline_bench_smoke
                 COMMAND lob_pipeline_bench --events 50000 --rate 200000 --yield)
        add_test(NAME pipeline_scaling_smoke
                 COMMAND lob_pipeline_bench --scaling --events 50000 --shards 2 --repeat 1 --yield)
        if(LOB_HAS_NET)
            add_test(NAME gateway_bench_smoke COMMAND lob_gateway_bench --orders 2000)
        endif()
    endif()
endif()
