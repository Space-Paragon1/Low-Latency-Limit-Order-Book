// libFuzzer target for the wire protocol decoders (see protocol_target.h).
//
//   cmake -S . -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DLOB_BUILD_FUZZERS=ON
//   cmake --build build-fuzz --target lob_protocol_fuzzer
//   mkdir -p corpus && cp fuzz/corpus/protocol/* corpus/
//   ./build-fuzz/lob_protocol_fuzzer corpus -max_total_time=60
//
// Needs a Clang with libFuzzer (Linux clang, or Homebrew LLVM on macOS;
// Apple's Xcode clang does not ship it).

#include "protocol_target.h"

#include <cstdio>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string err = lob::net::fuzz::checkInput(data, size);
    if (!err.empty()) {
        std::fprintf(stderr, "protocol fuzz: %s\n", err.c_str());
        std::abort();
    }
    return 0;
}
