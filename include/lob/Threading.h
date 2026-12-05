#pragma once

#include <string>

namespace lob {

// Pins the calling thread to one logical CPU.  Returns false when the
// platform has no hard affinity API (macOS) or the call fails; callers treat
// pinning as best effort.
bool pinThisThread(int cpu) noexcept;

// Asks the OS to treat the calling thread as latency-critical: on macOS the
// USER_INTERACTIVE QoS class (keeps it on performance cores); elsewhere a
// no-op, since pinning is the tool there.  Best effort.
void markLatencyCritical() noexcept;

// Names the calling thread for debuggers/profilers (truncated to the platform
// limit).  Best effort.
void nameThisThread(const std::string& name) noexcept;

// Number of logical CPUs, or 1 if unknown.
int hardwareThreads() noexcept;

}  // namespace lob
