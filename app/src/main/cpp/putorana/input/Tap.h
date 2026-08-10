#ifndef PUTORANA_INPUT_TAP_H
#define PUTORANA_INPUT_TAP_H

#include <glm/glm.hpp>

#include <vector>

namespace putorana::input {

/** One finger down and up again, without enough movement to be a drag. */
struct Tap {
    /**
     * Normalised in the ANDROID VIEW's coordinates: (0,0) top left, (1,1) bottom
     * right. Divided on the Kotlin side, where the View that produced the event
     * is in hand; see physics::ScreenPointToRay for why not here.
     * */
    glm::vec2 point{0.0f};
};

/**
 * Queued taps, drained by whoever acts on them.
 *
 * ## Why a queue and not a callback
 *
 * The JNI entry point runs on the render thread, because RenderThread posts it
 * to the same Handler that drives drawFrame, but it runs BETWEEN frames. At that
 * moment there may be no world, no swapchain, and no world matrix newer than the
 * last frame's. Answering a tap there would be answering it against a scene
 * nothing has updated. So it is recorded, exactly as putorana::worlds::Request
 * records a world switch, and acted on inside the next frame.
 *
 * ## No lock, and the reason it is allowed
 *
 * Both ends are the render thread: the push comes through RenderThread's
 * Handler, the drain from a behaviour's late update. That is the same rule
 * NativeRenderer states for everything under it, and this holds to it. A future
 * caller from the UI thread would need a lock, and would be the first thing here
 * to need one.
 * */
void Push(const Tap& tap);

/** Appends everything queued to `out` and empties the queue. */
void Drain(std::vector<Tap>& out);

/**
 * Throws away whatever is queued.
 *
 * Called when the surface goes, because a tap that arrived on the way to
 * background would otherwise be answered on the way back, against a world
 * rebuilt in the meantime and a camera pose from wherever the phone is now.
 * */
void Clear();

} // namespace putorana::input

#endif //PUTORANA_INPUT_TAP_H
