// Opt-in CPU phase timings for replay bottlenecks. Nested phases are inclusive.
#pragma once
#include <cstdlib>
#include <cstdint>
#include <nx/runtime.h>
#include "platform.h"
namespace nx::nvn::cpu_profile {
enum Phase { Draw, Compute, Descriptors, Textures, Pipeline, Count };
inline bool enabled() {
    static const bool on = std::getenv("NX_REPLAY_PROFILE") != nullptr;
    return on;
}
struct Sample { uint64_t ns = 0, calls = 0; };
inline thread_local Sample samples[Count];
struct Scope {
    Phase phase;
    uint64_t start;
    explicit Scope(Phase p) : phase(p), start(enabled() ? plat::monotonic_ns() : 0) {}
    ~Scope() {
        if (start) { samples[phase].ns += plat::monotonic_ns() - start; ++samples[phase].calls; }
    }
};
inline void report(uint64_t frames) {
    if (!enabled()) return;
    static thread_local uint64_t accumulated = 0;
    accumulated += frames;
    if (accumulated < 600) return;
    constexpr const char* names[] = {"draw-total", "compute-total", "descriptors", "textures", "pipeline-lookup"};
    for (unsigned k = 0; k < Count; ++k) {
        log("replay CPU phase %s: %.3f ms/frame, %.1f calls/frame over %llu frames (nested timings)",
            names[k], double(samples[k].ns) / 1e6 / accumulated,
            double(samples[k].calls) / accumulated, (unsigned long long)accumulated);
        samples[k] = {};
    }
    accumulated = 0;
}
}
