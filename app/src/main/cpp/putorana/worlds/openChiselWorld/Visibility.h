#ifndef PUTORANA_WORLDS_OPENCHISEL_VISIBILITY_H
#define PUTORANA_WORLDS_OPENCHISEL_VISIBILITY_H

#include <cstdint>

/**
 * What the reconstruction world is currently drawing, as three switches the user
 * owns.
 *
 * ## Why this is state rather than an argument
 *
 * Same reason recon::capture is. The overlay that flips these belongs to a world
 * KIND and outlives every world instance; the world itself is destroyed on every
 * trip to background and on every switch to another world and back. So the
 * answer cannot live on OpenChiselWorld, or the first press of the Home button
 * would silently turn everything back on. Process scope, like the voxels.
 *
 * ## Why three switches and not one debug flag
 *
 * Because they are how the plane work gets checked at all. An ARCore plane and
 * the TSDF surface it was found on occupy the same square metre of the room, so
 * with both drawn they z-fight, which is informative only once you already know
 * they agree. Taking the reconstruction away is what shows whether a plane
 * landed on the wall or a hand's width off it; taking the camera feed away is
 * what shows the geometry against a flat background instead of against a
 * photograph of the thing it is meant to be a model of.
 *
 * ## Threads
 *
 * Written from the UI thread, read on the render thread, once per frame each.
 * Atomics for exactly that, and relaxed because a toggle taking effect on this
 * frame or the next is not a distinction a finger can make.
 * */
namespace putorana::worlds::openChisel::visibility {

/**
 * The three layers, and the numbers are part of the contract: they cross JNI as
 * plain ints and NativeVisibility.kt hardcodes the same three. Adding one means
 * appending, never reordering.
 * */
enum class Layer : int32_t {
    /** The TSDF's chunk meshes: the room as marching cubes sees it. */
    Reconstruction = 0,
    /** ARCore's detected planes, drawn as their own polygons. */
    Planes = 1,
    /** The camera image behind everything. */
    CameraFeed = 2,

    /** Not a layer. The size of the array, and the bound every setter checks. */
    Count = 3,
};

/** All three start true: the app looks the way it always did until asked. */
bool Visible(Layer layer);

void SetVisible(Layer layer, bool visible);

} // namespace putorana::worlds::openChisel::visibility

#endif //PUTORANA_WORLDS_OPENCHISEL_VISIBILITY_H
