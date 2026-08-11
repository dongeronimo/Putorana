package dev.dongeronimo.arreconstructor

import android.view.ViewGroup

/**
 * The one slot a world's overlay lives in, and the swap between them.
 *
 * The container is a single empty view in activity_main.xml, positioned in the z
 * order so that everything belonging to the app rather than to a world (the
 * hamburger, the world menu, the debug report, the GPU timings) stays above it.
 * A world therefore cannot cover the control that switches away from it, which
 * is the failure mode of letting each world lay itself out over the whole
 * window.
 *
 * @param container the empty slot. Already inset against the cutout and the
 *   gesture area by the activity, so a world's own layout can treat its bounds
 *   as safe and does nothing about insets itself.
 * @param actions handed to every overlay this builds.
 */
class WorldUiHost(
    private val container: ViewGroup,
    private val actions: WorldActions,
) {

    /** What [current] belongs to. Null until the first [show]. */
    var world: WorldId? = null
        private set

    private var current: WorldUi? = null

    /**
     * Puts [world]'s overlay up, taking the previous one down.
     *
     * Asking for the world already showing does NOTHING, and that is the one
     * decision in this class. Picking the ticked menu entry rebuilds the native
     * world, and so does every return from background, but an overlay belongs to
     * a world KIND and not to a world instance (see [WorldUi]), so rebuilding it
     * in step would throw away whatever the user had set up in it to no purpose.
     *
     * The cost of that choice: an overlay showing something it read from native
     * will keep showing it across a rebuild. Nothing reads anything from native
     * yet. When something does, it needs its own refresh, the same way the GPU
     * timings poll rather than waiting to be told.
     */
    fun show(world: WorldId) {
        if (world == this.world) {
            return
        }
        current?.detach()
        this.world = world
        current = world.createUi().also { it.attach(container, actions) }
    }
}
