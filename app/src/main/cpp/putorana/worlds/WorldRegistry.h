#ifndef ARRECONSTRUCTOR_WORLDREGISTRY_H
#define ARRECONSTRUCTOR_WORLDREGISTRY_H

#include <cstdint>

namespace putorana::graphics {
class Device;
}

namespace putorana::worlds {

/**
 * Which world the app can show. The values ARE the wire format: they must match
 * WorldId.nativeId in WorldId.kt one for one, because that enum is what the
 * menu sends over JNI.
 *
 * Explicit numbers rather than the Kotlin enum's ordinal, so reordering the menu
 * cannot silently switch to the wrong scene — which is the failure the WorldId
 * comment was already worrying about.
 *
 * Contiguous, and kept that way. 1 was Behaviours, a world that was never
 * written, and OpenChisel was 2; retiring the first closed the gap behind it.
 * The price of closing a gap is that both enums have to be renumbered in the
 * same commit, and the reason it is affordable here is that doing only one side
 * produces a value neither enum knows: Request rejects it and says so, rather
 * than the wrong scene appearing. That stops being true the moment a renumber
 * SWAPS two values instead of shifting them.
 * */
enum class WorldKind : int32_t {
    Hello = 0,
    OpenChisel = 1,
};

/**
 * Asks for a world. Takes effect on the next frame that has a swapchain, which
 * is where the old one is destroyed and the new one built.
 *
 * RENDER THREAD ONLY, like everything else the renderer exposes — RenderThread.kt
 * hops the menu's selection onto it. Nothing here is locked.
 *
 * Asking for the world already showing REBUILDS it. That is deliberate: this is
 * the seam the load/unload path is tested through, and "tap the current entry to
 * reload it" is the cheapest way to exercise a teardown without backgrounding
 * the app.
 *
 * `nativeId` comes straight from Kotlin. One that matches no WorldKind is
 * logged and ignored, leaving whatever is on screen exactly where it was.
 * */
void Request(int32_t nativeId);

/**
 * Rebuilds whatever world is currently installed, without naming it.
 *
 * The same effect as re-requesting the current kind, and it exists so that a
 * caller who has no opinion about worlds does not have to acquire one. The
 * caller this was written for is the map load: replacing the voxels leaves the
 * node tree holding the PREVIOUS map's chunk meshes, and a world rebuild is what
 * drops them and re-derives the scene from the reconstruction (OpenChiselWorld's
 * CreateWorld asks for everything back). Making that caller pass a WorldKind
 * would mean the map store knowing which world it is being used from, which is
 * exactly backwards.
 *
 * RENDER THREAD ONLY, like Request. Takes effect on the next frame that has a
 * swapchain.
 * */
void Rebuild();

/**
 * Builds the requested world if it is not the one already installed, and builds
 * the first one of all.
 *
 * Called once per frame from the frame loop, AFTER the swapchain has been
 * confirmed — a world builds its pipelines against the surface format, so there
 * is nothing to build against before that.
 *
 * Does nothing on the frames in between, which is almost all of them.
 * */
void InstallIfNeeded(graphics::Device& device);

/**
 * The surface, and with it the Device and the world, went away.
 *
 * Only clears the "already tried" latch; the REQUESTED world survives, so an app
 * that was showing OpenChisel when it went to background is still showing it on
 * the way back. That is the whole reason this state lives here rather than in
 * the Device it outlives.
 * */
void OnSurfaceLost();

} // namespace putorana::worlds

#endif //ARRECONSTRUCTOR_WORLDREGISTRY_H
