#include "Visibility.h"

#include <android/log.h>

#include <atomic>

namespace putorana::worlds::openChisel::visibility {

namespace {

constexpr const char* kLogTag = "ARReconstructor";

constexpr auto kLayerCount = static_cast<size_t>(Layer::Count);

/**
 * One per layer, all on.
 *
 * An array of atomics rather than three named flags so that the JNI entry points
 * are one function each instead of six, and so that adding a layer is one
 * enumerator rather than a new pair of exported symbols.
 * */
std::atomic<bool> g_visible[kLayerCount] = {{true}, {true}, {true}};

const char* NameOf(Layer layer) {
    switch (layer) {
        case Layer::Reconstruction:
            return "reconstruction";
        case Layer::Planes:
            return "AR planes";
        case Layer::CameraFeed:
            return "camera feed";
        default:
            return "?";
    }
}

bool InRange(Layer layer) {
    const auto index = static_cast<int32_t>(layer);
    return index >= 0 && index < static_cast<int32_t>(kLayerCount);
}

} // namespace

bool Visible(Layer layer) {
    // An unknown layer reads as VISIBLE, which is the state that looks like the
    // app working. The alternative, defaulting to hidden, would turn a bad
    // enumerator crossing JNI into a blank screen with nothing to go on.
    if (!InRange(layer)) {
        return true;
    }
    return g_visible[static_cast<size_t>(layer)].load(std::memory_order_relaxed);
}

void SetVisible(Layer layer, bool visible) {
    if (!InRange(layer)) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "visibility: no layer %d",
                            static_cast<int32_t>(layer));
        return;
    }
    const bool previous =
            g_visible[static_cast<size_t>(layer)].exchange(visible, std::memory_order_relaxed);
    if (previous != visible) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "visibility: %s %s", NameOf(layer),
                            visible ? "shown" : "hidden");
    }
}

} // namespace putorana::worlds::openChisel::visibility
