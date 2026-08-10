#include "Tap.h"

#include <android/log.h>

namespace putorana::input {

namespace {

constexpr const char* kLogTag = "ARReconstructor";

/**
 * Small on purpose. Anything past this is a burst nothing is draining, which
 * means either the frame loop is not running or nobody in this world reads
 * taps, and in both cases replaying a backlog later is worse than dropping it.
 * */
constexpr size_t kMaxQueued = 8;

std::vector<Tap> g_taps;

} // namespace

void Push(const Tap& tap) {
    if (g_taps.size() >= kMaxQueued) {
        // Once per overflow rather than a counter, because the interesting fact
        // is that it happened at all: a user cannot generate eight undrained
        // taps by hand at 60 Hz.
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "input: dropping a tap, %zu already queued and undrained",
                            g_taps.size());
        return;
    }
    g_taps.push_back(tap);
}

void Drain(std::vector<Tap>& out) {
    out.insert(out.end(), g_taps.begin(), g_taps.end());
    g_taps.clear();
}

void Clear() {
    g_taps.clear();
}

} // namespace putorana::input
