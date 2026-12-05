#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // pthread_setaffinity_np, pthread_setname_np
#endif

#include "lob/Threading.h"

#include <thread>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace lob {

bool pinThisThread(int cpu) noexcept {
    if (cpu < 0) return false;
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<unsigned>(cpu), &set);
    return pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0;
#elif defined(_WIN32)
    if (cpu >= static_cast<int>(sizeof(DWORD_PTR) * 8)) return false;
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu) != 0;
#else
    // macOS exposes only affinity *hints* (thread_policy_set with
    // THREAD_AFFINITY_POLICY, ignored on Apple Silicon); report "not pinned".
    return false;
#endif
}

void markLatencyCritical() noexcept {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

void nameThisThread(const std::string& name) noexcept {
#if defined(__linux__)
    const std::string n = name.substr(0, 15);
    pthread_setname_np(pthread_self(), n.c_str());
#elif defined(__APPLE__)
    pthread_setname_np(name.substr(0, 63).c_str());
#else
    (void)name;
#endif
}

int hardwareThreads() noexcept {
    const unsigned n = std::thread::hardware_concurrency();
    return n == 0 ? 1 : static_cast<int>(n);
}

}  // namespace lob
