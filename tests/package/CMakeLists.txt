# A separate project built against an installed lob package, to prove that
# find_package(lob) works.  CI installs lob, then:
#
#   cmake -S tests/package -B build-consumer -DCMAKE_PREFIX_PATH=<install prefix>
#   cmake --build build-consumer && ctest --test-dir build-consumer
cmake_minimum_required(VERSION 3.16)
project(lob_package_consumer LANGUAGES CXX)

find_package(lob 2 CONFIG REQUIRED COMPONENTS core)

add_executable(consumer main.cpp)
if(TARGET lob::net)   # POSIX builds; brings lob::core with it
    target_link_libraries(consumer PRIVATE lob::net)
    target_compile_definitions(consumer PRIVATE CONSUMER_HAS_NET=1)
else()
    target_link_libraries(consumer PRIVATE lob::core)
endif()

enable_testing()
add_test(NAME consumer COMMAND consumer)
