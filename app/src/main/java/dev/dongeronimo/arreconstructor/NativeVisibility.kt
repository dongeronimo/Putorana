package dev.dongeronimo.arreconstructor

/**
 * What the reconstruction world is drawing: three switches, each straight
 * through to native.
 *
 * ## Why the state is native and not a field here
 *
 * The same reason [NativeMap.openName] and [NativeMap.captureEnabled] are. The
 * overlay that flips these belongs to a world KIND and is rebuilt whenever the
 * world is; the native world is destroyed on every trip to background and on
 * every switch away and back. A copy on this side would be reset by the first
 * press of the Home button, and a copy in saved instance state would come back
 * after a process death describing a world that no longer exists.
 *
 * ## Threads
 *
 * Safe from the UI thread, unlike almost everything else that reaches native:
 * each layer is an atomic, read once per frame by the renderer. Same contract as
 * [NativeMap.captureEnabled].
 *
 * ## The numbers
 *
 * They are the contract with `putorana::worlds::openChisel::visibility::Layer`
 * and there is nothing generating them on either side, so a layer may be
 * appended and never reordered.
 */
object NativeVisibility {

    init {
        // Process wide and idempotent, so whichever object is touched first does
        // the loading. Same as NativeRenderer and NativeMap.
        System.loadLibrary("arreconstructor")
    }

    /**
     * The TSDF's chunk meshes: the room as marching cubes sees it.
     *
     * Off is how an AR plane gets checked. With both drawn, a plane and the
     * surface it was found on occupy the same square metre and z-fight, which
     * only tells you they agree; taking this away is what shows whether the plane
     * landed on the wall or a hand's width off it.
     */
    var reconstruction: Boolean
        get() = nativeVisible(LAYER_RECONSTRUCTION)
        set(value) = nativeSetVisible(LAYER_RECONSTRUCTION, value)

    /** ARCore's detected planes, each drawn as its own boundary polygon. */
    var planes: Boolean
        get() = nativeVisible(LAYER_PLANES)
        set(value) = nativeSetVisible(LAYER_PLANES, value)

    /**
     * The camera image behind everything.
     *
     * Turning it off stops the upload as well as the drawing, so it is also the
     * cheapest frame this app can render, and it is what shows the geometry
     * against a flat background instead of against a photograph of the thing it
     * is meant to be a model of.
     */
    var cameraFeed: Boolean
        get() = nativeVisible(LAYER_CAMERA_FEED)
        set(value) = nativeSetVisible(LAYER_CAMERA_FEED, value)

    private const val LAYER_RECONSTRUCTION = 0
    private const val LAYER_PLANES = 1
    private const val LAYER_CAMERA_FEED = 2

    private external fun nativeVisible(layer: Int): Boolean

    private external fun nativeSetVisible(layer: Int, visible: Boolean)
}
